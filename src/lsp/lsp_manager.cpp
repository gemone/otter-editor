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
#include "platform/path.h"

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
  std::string ext = lowercase(
      platform::path_to_utf8(platform::path_from_utf8(path).extension()));
  if (!ext.empty() && ext.front() != '.')
    ext.insert(ext.begin(), '.');
  return ext;
}

// Exact-basename matching is the one claim that outranks an extension: the
// comparison is case-insensitive so a Windows "Xmake.lua" still matches.
std::string normalized_filename(const std::string &path) {
  return lowercase(
      platform::path_to_utf8(platform::path_from_utf8(path).filename()));
}

// Glob match: '*' stays inside one path component, '**' crosses '/', '?'
// matches one character. Patterns and text are already lowercase.
bool glob_match(std::string_view pattern, std::string_view text) {
  while (!pattern.empty()) {
    if (pattern[0] == '*') {
      if (pattern.size() >= 2 && pattern[1] == '*') {
        const std::string_view rest = pattern.substr(2);
        for (std::size_t i = 0; i <= text.size(); ++i)
          if (glob_match(rest, text.substr(i)))
            return true;
        return false;
      }
      const std::string_view rest = pattern.substr(1);
      for (std::size_t i = 0; i <= text.size(); ++i) {
        if (glob_match(rest, text.substr(i)))
          return true;
        if (i < text.size() && text[i] == '/')
          break;
      }
      return false;
    }
    if (text.empty())
      return false;
    if (pattern[0] == '?') {
      pattern.remove_prefix(1);
      text.remove_prefix(1);
      continue;
    }
    if (pattern[0] != text[0])
      return false;
    pattern.remove_prefix(1);
    text.remove_prefix(1);
  }
  return text.empty();
}

// A bare pattern ("*.xmake.lua") matches the basename; one with a slash
// ("xmake/**") may match any trailing sub-path, so configs stay relative and
// independent of where the workspace sits.
bool pattern_matches(const std::string &pattern, const std::string &path) {
  std::string normalized = lowercase(path);
  std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                 [](char c) { return c == '\\' ? '/' : c; });
  std::string glob = pattern;
  std::transform(glob.begin(), glob.end(), glob.begin(),
                 [](char c) { return c == '\\' ? '/' : c; });
  if (glob.find('/') == std::string::npos)
    return glob_match(glob, normalized_filename(normalized));
  for (std::size_t start = 0;;) {
    if (glob_match(glob, std::string_view(normalized).substr(start)))
      return true;
    const std::size_t slash = normalized.find('/', start);
    if (slash == std::string::npos || slash + 1 >= normalized.size())
      return false;
    start = slash + 1;
  }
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
                                 Args_source fallback_args,
                                 std::vector<std::string> filenames,
                                 std::vector<std::string> patterns) {
  for (auto &ext : extensions) {
    ext = lowercase(std::move(ext));
    if (!ext.empty() && ext.front() != '.')
      ext.insert(ext.begin(), '.');
  }
  for (auto &filename : filenames)
    filename = normalized_filename(filename);
  for (auto &pattern : patterns) {
    pattern = lowercase(std::move(pattern));
    std::transform(pattern.begin(), pattern.end(), pattern.begin(),
                   [](char c) { return c == '\\' ? '/' : c; });
  }
  Server_config config;
  config.name = std::move(name);
  config.language_id = std::move(language_id);
  config.extensions = std::move(extensions);
  config.filenames = std::move(filenames);
  config.patterns = std::move(patterns);
  config.command = std::move(command);
  config.args = std::move(args);
  config.fallback_args = std::move(fallback_args);
  ++config_generation_;
  // A later registration (Lua overriding a built-in) replaces the config.
  for (Server_config &existing : configs_) {
    if (existing.name == config.name) {
      existing = std::move(config);
      return;
    }
  }
  configs_.push_back(std::move(config));
}

void LspManager::register_server(std::string name, std::string language_id,
                                 std::vector<std::string> extensions,
                                 std::vector<std::string> filenames,
                                 std::string command, Args_source args,
                                 Args_source fallback_args,
                                 std::vector<std::string> patterns) {
  register_server(std::move(name), std::move(language_id),
                  std::move(extensions), std::move(command), std::move(args),
                  std::move(fallback_args), std::move(filenames),
                  std::move(patterns));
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
  const Server_config *config = find_config(path);
  return config == nullptr ? std::string{} : config->name;
}

const LspManager::Server_config *
LspManager::find_config(const std::string &path) const {
  const std::string filename = normalized_filename(path);
  for (const Server_config &config : configs_) {
    if (std::find(config.filenames.begin(), config.filenames.end(), filename) !=
        config.filenames.end())
      return &config;
  }
  for (const Server_config &config : configs_) {
    for (const std::string &pattern : config.patterns) {
      if (pattern_matches(pattern, path))
        return &config;
    }
  }
  const std::string extension = normalized_extension(path);
  for (const Server_config &config : configs_) {
    if (std::find(config.extensions.begin(), config.extensions.end(),
                  extension) != config.extensions.end())
      return &config;
  }
  return nullptr;
}

LspManager::Server_config *LspManager::find_config(const std::string &path) {
  // The scan is written once (const); the mutable wrapper is the Meyers
  // delegation so the tier order lives in exactly one place.
  return const_cast<Server_config *>(
      std::as_const(*this).find_config(path));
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

bool LspManager::restart(document::Document &doc, const std::string &path) {
  // A same-name replacement keeps the map key but changes the launch
  // arguments, so every client is potentially stale; dropping them also
  // reaps the child processes. Diagnostics belong to the old session.
  clients_.clear();
  sessions_.clear();
  diagnostics_.clear_all();
  return on_document_opened(doc, path);
}

bool LspManager::on_document_opened(document::Document &doc,
                                    const std::string &path) {
  on_document_closed(doc);

  Server_config *config = find_config(path);
  if (config == nullptr)
    return false;
  if (doc.byte_length() > kMaxSyncBytes) {
    log_.info("not syncing " + path + ": file exceeds the LSP size limit");
    return false;
  }

  const Client_key key{config->name, root_for(path)};
  auto existing = clients_.find(key);
  if (existing != clients_.end() && existing->second->crashed()) {
    cleanup_client(key);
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
    clients_[key] = std::move(owned);

    // The server launches AT the workspace root: its cwd and rootUri are
    // the project it indexes, not whichever file happened to open first.
    if (!client->start(config->command, args, key.root,
                       platform::path_to_uri(key.root),
                       config->language_id)) {
      log_.warning("cannot start " + config->command + " for " + path +
                   " (install the server binary to enable its features)");
      clients_.erase(key);
      return false;
    }
  }

  const std::string uri = platform::path_to_uri(path);
  Session session;
  session.doc = &doc;
  session.uri = uri;
  session.client = key;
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
  const auto client = clients_.find(session->client);
  if (client != clients_.end() &&
      client->second->capabilities().diagnostic_pull)
    session->pull_pending = true;
}

void LspManager::on_document_closed(document::Document &doc) {
  const auto it = sessions_.find(&doc);
  if (it == sessions_.end())
    return;
  const Session session = it->second;
  if (const auto client = clients_.find(session.client);
      client != clients_.end())
    client->second->did_close(session.uri);
  diagnostics_.clear(session.uri);
  sessions_.erase(it);
  // Recycle the instance once its last document closed: a workspace's
  // server lives exactly as long as the workspace has open documents.
  for (const auto &[other_doc, other] : sessions_)
    if (other.client == session.client)
      return;
  clients_.erase(session.client);
}

bool LspManager::tick() {
  bool changed = false;
  const auto now = std::chrono::steady_clock::now();

  for (auto &[doc, session] : sessions_) {
    if (!session.dirty || now - session.last_edit < kChangeDebounce)
      continue;
    const auto client = clients_.find(session.client);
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
    const auto client = clients_.find(session.client);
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

  std::vector<Client_key> crashed;
  for (auto &[key, client] : clients_) {
    client->tick();
    if (client->crashed())
      crashed.push_back(key);
  }
  for (const Client_key &key : crashed) {
    cleanup_client(key);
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
void LspManager::cleanup_client(const Client_key &key) {
  std::vector<const document::Document *> stale;
  for (const auto &[doc, session] : sessions_) {
    if (session.client == key) {
      diagnostics_.clear(session.uri);
      stale.push_back(doc);
    }
  }
  for (const document::Document *doc : stale)
    sessions_.erase(doc);
  // The fallback latch is per-server, not per-root: a provider failure in
  // any workspace arms the one-shot fallback for every future launch.
  for (Server_config &config : configs_) {
    if (config.name == key.name && config.launched_from_provider &&
        !config.fallback_used)
      config.fallback_pending = true;
  }
  clients_.erase(key);
}

void LspManager::set_workspace_root(std::string root) {
  if (!root.empty()) {
    std::filesystem::path p = platform::path_from_utf8(root);
    if (p.is_relative()) {
      std::error_code ec;
      const auto cwd = std::filesystem::current_path(ec);
      if (!ec)
        p = cwd / p;
    }
    root = platform::path_to_utf8(p.lexically_normal());
  }
  workspace_root_ = std::move(root);
}

std::string LspManager::root_for(const std::string &path) const {
  if (!workspace_root_.empty())
    return workspace_root_;
  const std::filesystem::path parent =
      platform::path_from_utf8(path).parent_path();
  std::error_code ec;
  const std::filesystem::path root =
      parent.empty() ? std::filesystem::current_path(ec) : parent;
  return ec ? std::string{}
            : platform::path_to_utf8(root.lexically_normal());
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
  const auto it = clients_.find(session->client);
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
