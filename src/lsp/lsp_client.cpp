#include "lsp/lsp_client.h"

#include "log/log.h"

#include <exception>
#include <utility>

namespace otter::lsp {

const otter::log::Logger LspClient::log_;

namespace {

bool enabled(const nlohmann::json &caps, const char *key) {
  const auto it = caps.find(key);
  if (it == caps.end())
    return false;
  return it->is_boolean() ? it->get<bool>() : it->is_object();
}

nlohmann::json initialize_params(const std::string &root_uri) {
  // Built outside the return literal: the nested literal-support shape is
  // deep enough that inline brace counting has already cost one review.
  const nlohmann::json code_action_caps = {
      {"dynamicRegistration", false},
      {"codeActionLiteralSupport",
       {{"codeActionKind",
         {{"valueSet",
           {"quickfix", "refactor", "refactor.extract", "refactor.inline",
            "refactor.rewrite", "source", "source.organizeImports",
            "source.fixAll"}}}}}},
      {"isPreferredSupport", true},
      {"disabledSupport", true}};
  return {
      {"processId", nullptr},
      {"clientInfo", {{"name", "otter"}, {"version", "0.1"}}},
      {"rootUri",
       root_uri.empty() ? nlohmann::json(nullptr) : nlohmann::json(root_uri)},
      {"capabilities",
       {{"general", {{"positionEncodings", {"utf-16"}}}},
        {"workspace", {{"workspaceFolders", false}, {"configuration", false}}},
        {"window", {{"workDoneProgress", false}}},
        {"textDocument",
         {{"synchronization",
           {{"dynamicRegistration", false},
            {"willSave", false},
            {"willSaveWaitUntil", false},
            {"didSave", false}}},
          {"publishDiagnostics",
           {{"relatedInformation", true},
            {"versionSupport", false},
            {"tagSupport", {{"valueSet", {1, 2}}}}}},
          {"completion",
           {{"dynamicRegistration", false},
            {"completionItem",
             {{"snippetSupport", false},
              {"documentationFormat", {"plaintext"}},
              {"resolveSupport", {{"properties", nlohmann::json::array()}}}}},
            {"contextSupport", false}}},
          {"hover",
           {{"dynamicRegistration", false}, {"contentFormat", {"plaintext"}}}},
          {"definition",
           {{"dynamicRegistration", false}, {"linkSupport", true}}},
          {"references", {{"dynamicRegistration", false}}},
          {"rename", {{"dynamicRegistration", false}}},
          {"formatting", {{"dynamicRegistration", false}}},
          {"rangeFormatting", {{"dynamicRegistration", false}}},
          {"codeAction", code_action_caps},
          {"signatureHelp",
           {{"dynamicRegistration", false},
            {"signatureInformation",
             {{"documentationFormat", {"plaintext"}},
              {"parameterInformation", {{"labelOffsetSupport", true}}}}}}},
          {"diagnostic",
           {{"dynamicRegistration", false},
            {"relatedDocumentSupport", false}}}}}}}};
}

} // namespace

LspClient::LspClient(std::unique_ptr<Transport> transport)
    : transport_(std::move(transport)) {}

LspClient::~LspClient() {
  if (transport_)
    transport_->stop();
}

bool LspClient::start(const std::string &command, std::vector<std::string> args,
                      const std::string &cwd, const std::string &root_uri,
                      const std::string &language_id) {
  if (state_ != State::uninitialized && state_ != State::crashed)
    return false;
  if (!transport_ || !transport_->start(command, args, cwd)) {
    state_ = State::crashed;
    return false;
  }
  state_ = State::initializing;
  language_id_ = language_id;

  request(
      "initialize", initialize_params(root_uri),
      [this](const nlohmann::json &result) {
        if (!result.is_object()) {
          log_.warning("initialize failed");
          mark_crashed();
          return;
        }
        const auto caps = result.find("capabilities");
        if (caps != result.end() && caps->is_object()) {
          capabilities_.completion = enabled(*caps, "completionProvider");
          capabilities_.hover = enabled(*caps, "hoverProvider");
          capabilities_.definition = enabled(*caps, "definitionProvider");
          capabilities_.references = enabled(*caps, "referencesProvider");
          capabilities_.rename = enabled(*caps, "renameProvider");
          capabilities_.formatting =
              enabled(*caps, "documentFormattingProvider");
          capabilities_.formatting_range =
              enabled(*caps, "documentRangeFormattingProvider");
          capabilities_.code_action = enabled(*caps, "codeActionProvider");
          capabilities_.signature_help =
              enabled(*caps, "signatureHelpProvider");
          capabilities_.signature_triggers.clear();
          if (const auto sig = caps->find("signatureHelpProvider");
              sig != caps->end() && sig->is_object()) {
            if (const auto triggers = sig->find("triggerCharacters");
                triggers != sig->end() && triggers->is_array()) {
              for (const auto &trigger : *triggers) {
                if (trigger.is_string() && !trigger.get<std::string>().empty())
                  capabilities_.signature_triggers.push_back(
                      trigger.get<std::string>());
              }
            }
          }
          capabilities_.diagnostic_pull = enabled(*caps, "diagnosticProvider");
        }
        send_notification("initialized", nlohmann::json::object());
        state_ = State::initialized;
        for (auto &queued : queued_)
          send_notification(std::move(queued.method), std::move(queued.params));
        queued_.clear();
      },
      std::chrono::seconds(10));
  return true;
}

void LspClient::did_open(const std::string &uri, const std::string &text) {
  versions_[uri] = 1;
  send_document_notification("textDocument/didOpen",
                             {{"textDocument",
                               {{"uri", uri},
                                {"languageId", language_id_},
                                {"version", 1},
                                {"text", text}}}});
}

void LspClient::did_change(const std::string &uri, const std::string &text) {
  std::uint64_t &version = versions_[uri];
  ++version;
  // Full sync: one change carrying the whole document. Incremental ranges
  // would need the pre-edit line text, which the edit notification no
  // longer has.
  send_document_notification(
      "textDocument/didChange",
      {{"textDocument", {{"uri", uri}, {"version", version}}},
       {"contentChanges", nlohmann::json::array({{{"text", text}}})}});
}

void LspClient::did_close(const std::string &uri) {
  send_document_notification("textDocument/didClose",
                             {{"textDocument", {{"uri", uri}}}});
  versions_.erase(uri);
}

void LspClient::tick() {
  if (state_ == State::uninitialized || state_ == State::stopped)
    return;

  if (transport_) {
    for (auto &payload : transport_->poll()) {
      // A server can put anything in a well-formed frame; a wrong field type
      // throws from json::value<T>() deep inside message handling. One bad
      // frame must not take the editor down.
      try {
        auto message = parse_message(payload);
        if (message)
          handle_message(*message);
        else
          log_.warning("dropping a non-JSON frame");
      } catch (const std::exception &error) {
        log_.warning(std::string("dropping a malformed frame: ") +
                     error.what());
      }
    }
    if (state_ != State::crashed && !transport_->alive()) {
      log_.warning("language server exited (code " +
                   std::to_string(transport_->exit_code()) + ")");
      mark_crashed();
    }
  }
  if (state_ == State::crashed)
    return;

  const auto now = std::chrono::steady_clock::now();
  std::vector<std::uint64_t> expired;
  for (const auto &[id, request] : pending_) {
    if (now >= request.deadline)
      expired.push_back(id);
  }
  for (const std::uint64_t id : expired) {
    auto it = pending_.find(id);
    if (it == pending_.end())
      continue;
    auto handler = std::move(it->second.handler);
    pending_.erase(it);
    if (handler)
      handler(nlohmann::json());
  }
}

void LspClient::shutdown() {
  queued_.clear();
  if (state_ != State::initialized) {
    state_ = State::stopped;
    return;
  }
  state_ = State::shutting_down;
  request(
      "shutdown", nlohmann::json::object(),
      [this](const nlohmann::json &) {
        send_notification("exit", nlohmann::json::object());
        state_ = State::stopped;
      },
      std::chrono::seconds(2));
}

std::uint64_t LspClient::request(std::string method, nlohmann::json params,
                                 Response_handler handler,
                                 std::chrono::milliseconds timeout) {
  if (!transport_ || state_ == State::crashed || state_ == State::stopped) {
    if (handler)
      handler(nlohmann::json());
    return 0;
  }
  const std::uint64_t id = next_id_++;
  const nlohmann::json message = {{"jsonrpc", "2.0"},
                                  {"id", id},
                                  {"method", std::move(method)},
                                  {"params", std::move(params)}};
  if (!send_json(message, "request")) {
    if (handler)
      handler(nlohmann::json());
    return 0;
  }
  pending_[id] =
      Pending_request{message["method"].get<std::string>(), std::move(handler),
                      std::chrono::steady_clock::now() + timeout};
  return id;
}

void LspClient::cancel(std::uint64_t id) {
  auto it = pending_.find(id);
  if (it == pending_.end())
    return;
  pending_.erase(it);
  if (transport_ && state_ == State::initialized) {
    const nlohmann::json notification = {{"jsonrpc", "2.0"},
                                         {"method", "$/cancelRequest"},
                                         {"params", {{"id", id}}}};
    (void)transport_->send(notification.dump());
  }
}

void LspClient::mark_crashed() {
  if (state_ == State::crashed)
    return;
  state_ = State::crashed;
  queued_.clear();
  fail_pending();
}

void LspClient::send_document_notification(std::string method,
                                           nlohmann::json params) {
  if (state_ == State::initialized) {
    send_notification(std::move(method), std::move(params));
  } else if (state_ == State::initializing) {
    if (method == "textDocument/didChange") {
      // Full-sync changes supersede each other: replace the queued one for
      // this document in place so the queue stays bounded and ordered.
      const auto &uri = params["textDocument"]["uri"];
      for (auto &queued : queued_) {
        if (queued.method == method &&
            queued.params["textDocument"]["uri"] == uri) {
          queued.params = std::move(params);
          return;
        }
      }
    }
    queued_.push_back(
        Queued_notification{std::move(method), std::move(params)});
  }
}

void LspClient::fail_pending() {
  auto pending = std::move(pending_);
  pending_.clear();
  for (auto &[id, request] : pending) {
    if (request.handler)
      request.handler(nlohmann::json());
  }
}

void LspClient::handle_message(const JsonRpcMessage &message) {
  switch (message.kind) {
  case JsonRpcMessage::Kind::response:
    handle_response(message);
    break;
  case JsonRpcMessage::Kind::notification:
    handle_notification(message);
    break;
  case JsonRpcMessage::Kind::request: {
    // The client declares no server-to-client requests; answer politely.
    const nlohmann::json response = {
        {"jsonrpc", "2.0"},
        {"id", message.id},
        {"error", {{"code", -32601}, {"message", "method not found"}}}};
    if (transport_)
      (void)transport_->send(response.dump());
    break;
  }
  case JsonRpcMessage::Kind::invalid:
    log_.warning("dropping an invalid JSON-RPC message");
    break;
  }
}

void LspClient::handle_response(const JsonRpcMessage &message) {
  auto it = pending_.find(message.id);
  if (it == pending_.end())
    return; // timed out or cancelled
  const std::string method = it->second.method;
  auto handler = std::move(it->second.handler);
  pending_.erase(it);
  if (message.has_error) {
    if (message.error_code != ErrorCode::RequestCancelled &&
        message.error_code != ErrorCode::ContentModified)
      log_.warning(method + " failed: " + message.error_message);
    if (handler)
      handler(nlohmann::json());
    return;
  }
  if (handler)
    handler(message.result);
}

void LspClient::handle_notification(const JsonRpcMessage &message) {
  if (message.method == "textDocument/publishDiagnostics") {
    const auto uri = message.params.find("uri");
    if (uri != message.params.end() && uri->is_string() &&
        diagnostics_handler_) {
      diagnostics_handler_(uri->get<std::string>(), message.params);
    }
    return;
  }
  if (message.method == "window/logMessage" ||
      message.method == "window/showMessage") {
    const auto text = message.params.find("message");
    if (text == message.params.end() || !text->is_string())
      return;
    const std::string &line = text->get<std::string>();
    // LSP MessageType: 1 Error, 2 Warning, 3 Info, 4 Log.
    const auto type = message.params.find("type");
    switch (type != message.params.end() && type->is_number_integer()
                ? type->get<int>()
                : 3) {
    case 1:
      log_.error(line);
      break;
    case 2:
      log_.warning(line);
      break;
    case 4:
      log_.debug(line);
      break;
    default:
      log_.info(line);
      break;
    }
  }
}

void LspClient::send_notification(std::string method, nlohmann::json params) {
  if (!transport_)
    return;
  const nlohmann::json message = {{"jsonrpc", "2.0"},
                                  {"method", std::move(method)},
                                  {"params", std::move(params)}};
  send_json(message, "notification");
}

bool LspClient::send_json(const nlohmann::json &message,
                          std::string_view what) {
  if (transport_->send(message.dump()))
    return true;
  // A full pipe/buffer is transient (Child::write reports a 2 s backpressure
  // timeout); only a dead transport is a crash.
  if (transport_->alive())
    log_.warning("{} write failed; dropped", what);
  else
    mark_crashed();
  return false;
}

} // namespace otter::lsp
