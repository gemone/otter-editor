// Transport: the byte pipe between the LSP client and a language server.
// stdio is the only implementation in stage 11; the interface exists so
// tests (and later TCP or socket transports) can substitute one.

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace otter::lsp {

class Transport {
public:
  virtual ~Transport() = default;

  // Spawn (or connect to) the server. False when it cannot be started.
  virtual bool start(const std::string &command,
                     const std::vector<std::string> &args,
                     const std::string &cwd) = 0;
  virtual void stop() = 0;
  // Send one complete JSON payload (the transport adds the frame header).
  virtual bool send(std::string_view payload) = 0;
  // Complete JSON payloads received since the last call.
  virtual std::vector<std::string> poll() = 0;
  virtual bool alive() const = 0;
  virtual int exit_code() const = 0;
};

// The platform stdio transport; nullptr-free: on platforms without a
// subprocess implementation start() simply fails.
std::unique_ptr<Transport> make_stdio_transport();

} // namespace otter::lsp
