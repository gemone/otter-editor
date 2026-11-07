#pragma once

#include "lsp/transport.h"

#include <memory>

namespace otter::log {
class Logger;
}

namespace otter::lsp {

class StdioTransport final : public Transport {
  static const otter::log::Logger log_;

public:
  StdioTransport();
  ~StdioTransport() override;

  StdioTransport(const StdioTransport &) = delete;
  StdioTransport &operator=(const StdioTransport &) = delete;

  bool start(const std::string &command, const std::vector<std::string> &args,
             const std::string &cwd) override;
  void stop() override;
  bool send(std::string_view payload) override;
  std::vector<std::string> poll() override;
  bool alive() const override;
  int exit_code() const override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace otter::lsp
