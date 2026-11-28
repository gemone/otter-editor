// Routes open documents to language servers, owns the clients and the
// diagnostic store. One client per (server, WORKSPACE ROOT): language
// servers index a project, not a tab — a workspace with C++ and Lua runs
// one server per language, and documents from a second directory get a
// client rooted there instead of riding the first spawn's root.

#pragma once

#include "lsp/diagnostic_store.h"
#include "lsp/lsp_client.h"

#include <chrono>
#include <compare>
#include <map>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace otter::log {
class Logger;
}

namespace otter::document {
class Document;
}

namespace otter::lsp {

class LspManager {
  static const otter::log::Logger log_;

public:
  using Transport_factory = std::function<std::unique_ptr<Transport>()>;

  // Launch arguments: a fixed list, or computed at launch time (the
  // built-in lua-language-server passes a generated --configpath whose
  // workspace.library points at the shipped type definitions, whose path
  // is only known once the executable location is). A provider that throws
  // is logged and answered with an empty list — a bad provider degrades the
  // launch, not the session.
  using Args_provider = std::function<std::vector<std::string>()>;
  using Args_source = std::variant<std::vector<std::string>, Args_provider>;

  explicit LspManager(Transport_factory factory = {});
  ~LspManager();

  LspManager(const LspManager &) = delete;
  LspManager &operator=(const LspManager &) = delete;

  // `args` accepts a plain vector (every existing call site keeps
  // compiling unchanged through the vector overload below) or an
  // Args_provider. `fallback_args` (optional) answers ONCE, when a
  // provider-backed launch failed to initialize (the client crashed or
  // the handshake timed out): the next start of that server runs with
  // the fallback instead, and never again (the latch keeps a broken
  // server from doc/configpath flip-flopping).
  void register_server(std::string name, std::string language_id,
                       std::vector<std::string> extensions, std::string command,
                       Args_source args = {}, Args_source fallback_args = {},
                       std::vector<std::string> filenames = {},
                       std::vector<std::string> patterns = {});
  // Filename-first spelling: exact basenames (case-insensitive) claim a file
  // ahead of every extension match, so e.g. xmake.lua can use its own Lua
  // server config without taking the generic ".lua" one away.
  void register_server(std::string name, std::string language_id,
                       std::vector<std::string> extensions,
                       std::vector<std::string> filenames, std::string command,
                       Args_source args = {}, Args_source fallback_args = {},
                       std::vector<std::string> patterns = {});
  // The plain-vector spelling.
  void register_server(std::string name, std::string language_id,
                       std::vector<std::string> extensions, std::string command,
                       std::vector<std::string> args);

  // False when no server matches the path, the file is too large, or the
  // server cannot be started. The document stays usable either way.
  bool on_document_opened(document::Document &doc, const std::string &path);
  // Bumped by every register_server(); the App uses it to reattach the
  // startup document whose client was launched before init.lua ran.
  std::size_t config_generation() const { return config_generation_; }
  // Drop every client (their launch arguments may predate a registration)
  // and open `doc` again with the current configs.
  bool restart(document::Document &doc, const std::string &path);
  void on_document_changed(document::Document &doc);
  void on_document_closed(document::Document &doc);

  // Poll servers, flush debounced didChange notifications and reap crashed
  // clients. True when the visible state changed (a redraw is due).
  bool tick();

  // The root language servers are launched for (the current workspace).
  // Empty falls back per document to the file's parent directory. The
  // root participates in the client key, so documents from outside the
  // workspace still get a correctly rooted server.
  void set_workspace_root(std::string root);

  const DiagnosticStore &diagnostics() const { return diagnostics_; }
  std::string uri_for(const document::Document &doc) const;
  // The server that would handle this path (config match, before opening).
  std::string server_for_path(const std::string &path) const;
  bool has_client_for(const document::Document &doc) const;
  LspClient *client_for(document::Document &doc);
  std::size_t client_count() const { return clients_.size(); }

  // Called on the UI thread after a URI's diagnostics are replaced.
  using Diagnostics_callback = std::function<void(const std::string &uri)>;
  void set_diagnostics_callback(Diagnostics_callback callback) {
    diagnostics_callback_ = std::move(callback);
  }

private:
  struct Server_config {
    std::string name;
    std::string language_id;
    std::vector<std::string> extensions; // lowercase, leading dot
    // Exact basenames (lowercase) that outrank any extension match.
    std::vector<std::string> filenames;
    // Glob patterns matched against the path (lowercase, '/'-separated).
    // A pattern without '/' matches the basename; otherwise it may match a
    // trailing sub-path. '*' stays inside one component, '**' crosses '/'.
    std::vector<std::string> patterns;
    std::string command;
    Args_source args;
    Args_source fallback_args;
    // Fallback bookkeeping (see register_server): armed when a
    // provider-backed client died, consumed by the next launch, spent
    // after the one restart.
    bool launched_from_provider = false;
    bool fallback_pending = false;
    bool fallback_used = false;
  };

  // The identity of a server instance: one per (server, workspace root).
  struct Client_key {
    std::string name;
    std::string root;
    auto operator<=>(const Client_key &) const = default;
  };

  struct Session {
    document::Document *doc = nullptr;
    std::string uri;
    Client_key client;
    bool dirty = false;
    std::chrono::steady_clock::time_point last_edit;
    // Pull diagnostics: one throttled textDocument/diagnostic after edits,
    // only when the server advertises diagnosticProvider.
    bool pull_pending = false;
    std::chrono::steady_clock::time_point last_pull;
  };

  // Filename matches outrank extension matches; the first matching config wins
  // inside each tier.
  const Server_config *find_config(const std::string &path) const;
  // The mutable overload serves the launch path (the fallback latch
  // mutates the config).
  Server_config *find_config(const std::string &path);
  Session *session_for(const document::Document &doc);
  Session *session_for_uri(const std::string &uri);
  // Some servers canonicalize the URI they report (clangd expands Windows
  // 8.3 short names), so fall back to file identity when the strings differ.
  Session *session_for_equivalent_uri(const std::string &uri);
  void ingest_diagnostics(const std::string &uri, const nlohmann::json &params);
  void cleanup_client(const Client_key &key);
  // The launch root for one document: the workspace root when set, the
  // file's parent directory otherwise (both lexically normalized).
  std::string root_for(const std::string &path) const;

  Transport_factory factory_;
  std::vector<Server_config> configs_;
  std::size_t config_generation_ = 0;
  std::map<Client_key, std::unique_ptr<LspClient>> clients_;
  std::string workspace_root_;
  std::unordered_map<const document::Document *, Session> sessions_;
  DiagnosticStore diagnostics_;
  bool diagnostics_changed_ = false;
  Diagnostics_callback diagnostics_callback_;
};

} // namespace otter::lsp
