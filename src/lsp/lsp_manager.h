// Routes open documents to language servers, owns the clients and the
// diagnostic store. One client per server name, shared by its documents.

#pragma once

#include "lsp/diagnostic_store.h"
#include "lsp/lsp_client.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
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

  explicit LspManager(Transport_factory factory = {});
  ~LspManager();

  LspManager(const LspManager &) = delete;
  LspManager &operator=(const LspManager &) = delete;

  void register_server(std::string name, std::string language_id,
                       std::vector<std::string> extensions, std::string command,
                       std::vector<std::string> args = {});

  // False when no server matches the path, the file is too large, or the
  // server cannot be started. The document stays usable either way.
  bool on_document_opened(document::Document &doc, const std::string &path);
  void on_document_changed(document::Document &doc);
  void on_document_closed(document::Document &doc);

  // Poll servers, flush debounced didChange notifications and reap crashed
  // clients. True when the visible state changed (a redraw is due).
  bool tick();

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
    std::string command;
    std::vector<std::string> args;
  };

  struct Session {
    document::Document *doc = nullptr;
    std::string uri;
    std::string client_name;
    bool dirty = false;
    std::chrono::steady_clock::time_point last_edit;
    // Pull diagnostics: one throttled textDocument/diagnostic after edits,
    // only when the server advertises diagnosticProvider.
    bool pull_pending = false;
    std::chrono::steady_clock::time_point last_pull;
  };

  const Server_config *find_config(const std::string &extension) const;
  Session *session_for(const document::Document &doc);
  Session *session_for_uri(const std::string &uri);
  // Some servers canonicalize the URI they report (clangd expands Windows
  // 8.3 short names), so fall back to file identity when the strings differ.
  Session *session_for_equivalent_uri(const std::string &uri);
  void ingest_diagnostics(const std::string &uri, const nlohmann::json &params);
  void cleanup_client(const std::string &name);

  Transport_factory factory_;
  std::vector<Server_config> configs_;
  std::unordered_map<std::string, std::unique_ptr<LspClient>> clients_;
  std::unordered_map<const document::Document *, Session> sessions_;
  DiagnosticStore diagnostics_;
  bool diagnostics_changed_ = false;
  Diagnostics_callback diagnostics_callback_;
};

} // namespace otter::lsp
