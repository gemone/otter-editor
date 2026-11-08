#include "lsp/lsp_manager.h"

#include "document/document.h"
#include "log/log.h"
#include "lsp/position.h"
#include "platform/uri.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <utility>

namespace otter::lsp {

const otter::log::Logger LspManager::log_;

namespace {

const otter::log::Logger log_;

constexpr std::size_t kMaxSyncBytes = 32 * 1024 * 1024;
constexpr auto kChangeDebounce = std::chrono::milliseconds(100);

std::string lowercase(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return text;
}

// The launch list of one registration: a fixed vector answers as it is;
// a provider runs now (a throw is logged and answered with an empty
// list — a bad provider degrades the launch, not the session).
std::vector<std::string> resolve_args(const LspManager::Args_source &source) {
  if (const auto *list = std::get_if<std::vector<std::string>>(&source))
    return *list;
  if (const auto *provider = std::get_if<LspManager::Args_provider>(&source)) {
    if (*provider == nullptr)
      return {};
    try {
      return (*provider)();
    } catch (const std::exception &error) {
      log_.warning("server args provider failed: {}", error.what());
    }
  }
  return {};
}

bool source_is_provider(const LspManager::Args_source &source) {
  return std::holds_alternative<LspManager::Args_provider>(source);
}

std::string normalized_extension(const std::string &path) {
  std::string ext = lowercase(std::filesystem::path(path).extension().string());
  if (!ext.empty() && ext.front() != '.')
    ext.insert(ext.begin(), '.');
  return ext;
}

Position json_position(const nlohmann::json &node) {
  Position pos;
  if (!node.is_object())
    return pos;
  pos.line = node.value("line", 0u);
  pos.character = node.value("character", 0u);
  return pos;
}

std::string message_text(const nlohmann::json &node) {
  if (node.is_string())
    return node.get<std::string>();
  if (node.is_object()) {
    const auto value = node.find("value");
    if (value != node.end() && value->is_string())
      return value->get<std::string>();
  }
  return {};
}

std::string code_text(const nlohmann::json &node) {
  if (node.is_string())
    return node.get<std::string>();
  if (node.is_number_integer())
    return std::to_string(node.get<long long>());
  return {};
}

} // namespace

LspManager::LspManager(Transport_factory factory)
    : factory_(std::move(factory)) {}

LspManager::~LspManager() = default;

void LspManager::register_server(std::string name, std::string language_id,
                                 std::vector<std::string> extensions,
                                 std::string command, Args_source args,
                                 Args_source fallback_args) {
  for (auto &ext : extensions) {
    ext = lowercase(std::move(ext));
    if (!ext.empty() && ext.front() != '.')
      ext.insert(ext.begin(), '.');
  }
  Server_config config;
  config.name = std::move(name);
  config.language_id = std::move(language_id);
  config.extensions = std::move(extensions);
  config.command = std::move(command);
  config.args = std::move(args);
  config.fallback_args = std::move(fallback_args);
  // A later registration (Lua overriding a built-in) replaces the config.
  for (Server_config &existing : configs_) {
    if (existing.name == config.name) {
      existing = std::move(config);
      return;
    }
  }
  configs_.push_back(std::move(config));
}

// The plain-vector spelling: wraps into the Args_source overload (a
// braced argument list only ever matches this overload, so the existing
// call sites keep compiling unchanged).
void LspManager::register_server(std::string name, std::string language_id,
                                 std::vector<std::string> extensions,
                                 std::string command,
                                 std::vector<std::string> args) {
  register_server(std::move(name), std::move(language_id),
                  std::move(extensions), std::move(command),
                  Args_source{std::move(args)}, Args_source{});
}

std::string LspManager::server_for_path(const std::string &path) const {
  const Server_config *config = find_config(normalized_extension(path));
  return config == nullptr ? std::string{} : config->name;
}

const LspManager::Server_config *
LspManager::find_config(const std::string &extension) const {
  for (const Server_config &config : configs_) {
    if (std::find(config.extensions.begin(), config.extensions.end(),
                  extension) != config.extensions.end())
      return &config;
  }
  return nullptr;
}

LspManager::Server_config *
LspManager::find_config(const std::string &extension) {
  for (Server_config &config : configs_) {
    if (std::find(config.extensions.begin(), config.extensions.end(),
                  extension) != config.extensions.end())
      return &config;
  }
  return nullptr;
}

LspManager::Session *LspManager::session_for(const document::Document &doc) {
  const auto it = sessions_.find(&doc);
  return it == sessions_.end() ? nullptr : &it->second;
}

LspManager::Session *LspManager::session_for_uri(const std::string &uri) {
  for (auto &[doc, session] : sessions_) {
    if (session.uri == uri)
      return &session;
  }
  return nullptr;
}

LspManager::Session *
LspManager::session_for_equivalent_uri(const std::string &uri) {
  const std::filesystem::path incoming = platform::uri_to_path(uri);
  if (incoming.empty())
    return nullptr;
  for (auto &[doc, session] : sessions_) {
    std::error_code ec;
    if (std::filesystem::equivalent(incoming,
                                    platform::uri_to_path(session.uri), ec) &&
        !ec)
      return &session;
  }
  return nullptr;
}

bool LspManager::on_document_opened(document::Document &doc,
                                    const std::string &path) {
  on_document_closed(doc);

  const std::string ext = normalized_extension(path);
  Server_config *config = ext.empty() ? nullptr : find_config(ext);
  if (config == nullptr)
    return false;
  if (doc.byte_length() > kMaxSyncBytes) {
    log_.info("not syncing " + path + ": file exceeds the LSP size limit");
    return false;
  }

  auto existing = clients_.find(config->name);
  if (existing != clients_.end() && existing->second->crashed()) {
    cleanup_client(config->name);
    existing = clients_.end();
  }

  LspClient *client = nullptr;
  if (existing != clients_.end()) {
    client = existing->second.get();
  } else {
    // The launch list: a latched fallback (a previous provider launch
    // died) answers once, then never again.
    std::vector<std::string> args;
    if (config->fallback_pending) {
      config->fallback_pending = false;
      config->fallback_used = true;
      config->launched_from_provider = false;
      log_.info("restarting " + config->command + " with fallback arguments");
      args = resolve_args(config->fallback_args);
    } else {
      args = resolve_args(config->args);
      config->launched_from_provider = source_is_provider(config->args);
    }

    auto transport = factory_ ? factory_() : make_stdio_transport();
    auto owned = std::make_unique<LspClient>(std::move(transport));
    owned->set_diagnostics_handler(
        [this](const std::string &uri, const nlohmann::json &params) {
          ingest_diagnostics(uri, params);
        });
    client = owned.get();
    clients_[config->name] = std::move(owned);

    const std::filesystem::path file(path);
    const std::filesystem::path parent = file.parent_path();
    std::error_code ec;
    const std::filesystem::path root =
        parent.empty() ? std::filesystem::current_path(ec) : parent;
    if (!client->start(config->command, args,
                       parent.empty() ? std::string{} : parent.string(),
                       platform::path_to_uri(root), config->language_id)) {
      log_.warning("cannot start " + config->command + " for " + path +
                   " (install the server binary to enable its features)");
      clients_.erase(config->name);
      return false;
    }
  }

  const std::string uri = platform::path_to_uri(path);
  Session session;
  session.doc = &doc;
  session.uri = uri;
  session.client_name = config->name;
  sessions_[&doc] = std::move(session);
  client->did_open(uri, doc.text_in_range(0, doc.byte_length()));
  return true;
}

void LspManager::on_document_changed(document::Document &doc) {
  Session *session = session_for(doc);
  if (session == nullptr)
    return;
  session->dirty = true;
  session->last_edit = std::chrono::steady_clock::now();
  const auto client = clients_.find(session->client_name);
  if (client != clients_.end() &&
      client->second->capabilities().diagnostic_pull)
    session->pull_pending = true;
}

void LspManager::on_document_closed(document::Document &doc) {
  const auto it = sessions_.find(&doc);
  if (it == sessions_.end())
    return;
  const Session &session = it->second;
  if (const auto client = clients_.find(session.client_name);
      client != clients_.end())
    client->second->did_close(session.uri);
  diagnostics_.clear(session.uri);
  sessions_.erase(it);
}

bool LspManager::tick() {
  bool changed = false;
  const auto now = std::chrono::steady_clock::now();

  for (auto &[doc, session] : sessions_) {
    if (!session.dirty || now - session.last_edit < kChangeDebounce)
      continue;
    const auto client = clients_.find(session.client_name);
    if (client == clients_.end())
      continue;
    client->second->did_change(session.uri,
                               doc->text_in_range(0, doc->byte_length()));
    session.dirty = false;
  }

  // Pull diagnostics (LSP 3.17): one request per document, at most every
  // 300 ms, only when the server advertises diagnosticProvider.
  constexpr auto kPullThrottle = std::chrono::milliseconds(300);
  for (auto &[doc, session] : sessions_) {
    if (!session.pull_pending || now - session.last_pull < kPullThrottle)
      continue;
    const auto client = clients_.find(session.client_name);
    if (client == clients_.end() ||
        client->second->state() != LspClient::State::initialized)
      continue;
    session.pull_pending = false;
    session.last_pull = now;
    const std::string uri = session.uri;
    (void)client->second->request(
        "textDocument/diagnostic", {{"textDocument", {{"uri", uri}}}},
        [this, uri](const nlohmann::json &result) {
          if (!result.is_object())
            return;
          const auto kind = result.find("kind");
          if (kind == result.end() || !kind->is_string() ||
              kind->get<std::string>() != "full")
            return; // "unchanged" or a malformed report: nothing to apply
          const auto items = result.find("items");
          if (items == result.end() || !items->is_array())
            return;
          ingest_diagnostics(uri, {{"diagnostics", *items}});
        },
        std::chrono::seconds(5));
  }

  std::vector<std::string> crashed;
  for (auto &[name, client] : clients_) {
    client->tick();
    if (client->crashed())
      crashed.push_back(name);
  }
  for (const std::string &name : crashed) {
    cleanup_client(name);
    changed = true;
  }

  if (diagnostics_changed_) {
    diagnostics_changed_ = false;
    changed = true;
  }
  return changed;
}

// A provider-backed client just died (crash or handshake timeout): the
// config's one fallback restart arms here, so the next launch of the
// server runs with the fallback arguments instead of the failed ones.
void LspManager::cleanup_client(const std::string &name) {
  std::vector<const document::Document *> stale;
  for (const auto &[doc, session] : sessions_) {
    if (session.client_name == name) {
      diagnostics_.clear(session.uri);
      stale.push_back(doc);
    }
  }
  for (const document::Document *doc : stale)
    sessions_.erase(doc);
  for (Server_config &config : configs_) {
    if (config.name == name && config.launched_from_provider &&
        !config.fallback_used)
      config.fallback_pending = true;
  }
  clients_.erase(name);
}

std::string LspManager::uri_for(const document::Document &doc) const {
  const auto it = sessions_.find(&doc);
  return it == sessions_.end() ? std::string{} : it->second.uri;
}

bool LspManager::has_client_for(const document::Document &doc) const {
  return sessions_.find(&doc) != sessions_.end();
}

LspClient *LspManager::client_for(document::Document &doc) {
  Session *session = session_for(doc);
  if (session == nullptr)
    return nullptr;
  const auto it = clients_.find(session->client_name);
  return it == clients_.end() ? nullptr : it->second.get();
}

void LspManager::ingest_diagnostics(const std::string &uri,
                                    const nlohmann::json &params) {
  Session *session = session_for_uri(uri);
  if (session == nullptr)
    session = session_for_equivalent_uri(uri);
  if (session == nullptr || session->doc == nullptr) {
    log_.debug("diagnostics for unknown uri " + uri);
    return; // the document closed before the notification arrived
  }
  const document::Document &doc = *session->doc;
  const std::string &session_uri = session->uri;

  std::vector<Diagnostic> diagnostics;
  const auto list = params.find("diagnostics");
  if (list != params.end() && list->is_array()) {
    diagnostics.reserve(list->size());
    for (const auto &node : *list) {
      if (!node.is_object())
        continue;
      Diagnostic diagnostic;
      const auto range = node.find("range");
      if (range != node.end() && range->is_object()) {
        const auto start = range->find("start");
        const auto end = range->find("end");
        if (start != range->end())
          diagnostic.start_byte = from_lsp_position(doc, json_position(*start));
        if (end != range->end())
          diagnostic.end_byte = from_lsp_position(doc, json_position(*end));
      }
      const int severity = node.value("severity", 1);
      diagnostic.severity =
          static_cast<DiagnosticSeverity>(std::clamp(severity, 1, 4));
      if (const auto code = node.find("code"); code != node.end())
        diagnostic.code = code_text(*code);
      diagnostic.source = node.value("source", std::string{});
      if (const auto message = node.find("message"); message != node.end()) {
        diagnostic.message = message_text(*message);
        diagnostic.message_is_markup = message->is_object();
      }
      if (const auto tags = node.find("tags");
          tags != node.end() && tags->is_array()) {
        for (const auto &tag : *tags)
          if (tag.is_number_integer())
            diagnostic.tags |=
                static_cast<std::uint8_t>(std::clamp(tag.get<int>(), 1, 2));
      }
      if (const auto related = node.find("relatedInformation");
          related != node.end() && related->is_array()) {
        for (const auto &item : *related) {
          if (!item.is_object())
            continue;
          RelatedInfo info;
          if (const auto location = item.find("location");
              location != item.end() && location->is_object()) {
            info.uri = location->value("uri", std::string{});
            if (info.uri == uri) {
              if (const auto range = location->find("range");
                  range != location->end() && range->is_object()) {
                if (const auto start = range->find("start");
                    start != range->end())
                  info.start_byte =
                      from_lsp_position(doc, json_position(*start));
                if (const auto end = range->find("end"); end != range->end())
                  info.end_byte = from_lsp_position(doc, json_position(*end));
              }
            }
          }
          info.message = message_text(item.value("message", nlohmann::json{}));
          diagnostic.related.push_back(std::move(info));
        }
      }
      diagnostics.push_back(std::move(diagnostic));
    }
  }

  // Key by the URI the editor uses for the session, not by the server's
  // spelling, so queries from the app and Lua always hit the same entry.
  diagnostics_.set(session_uri, std::move(diagnostics));
  diagnostics_changed_ = true;
  if (diagnostics_callback_)
    diagnostics_callback_(session_uri);
}

} // namespace otter::lsp
