#include "lsp/stdio_transport.h"

#include "lsp/json_rpc.h"
#include "process/process.h"

#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace otter::lsp {

struct StdioTransport::Impl {
  std::unique_ptr<process::Child> child;
  FrameDecoder decoder; // I/O thread only
  std::mutex frames_mtx;
  std::deque<std::string> frames;
};

StdioTransport::StdioTransport() : impl_(std::make_unique<Impl>()) {}
StdioTransport::~StdioTransport() { stop(); }

bool StdioTransport::start(const std::string &command,
                           const std::vector<std::string> &args,
                           const std::string &cwd) {
  if (impl_->child)
    return false;
  Impl *impl = impl_.get(); // lives until stop() joins the I/O thread
  process::Spawn_options options;
  options.command = command;
  options.args = args;
  options.cwd = cwd;
  options.on_stdout = [impl](std::string_view bytes) {
    for (std::string &frame : impl->decoder.feed(bytes)) {
      std::lock_guard lock(impl->frames_mtx);
      impl->frames.push_back(std::move(frame));
    }
  };
  options.on_stderr = [](std::string_view bytes) {
    std::fprintf(stderr, "lsp[stderr]: %.*s", static_cast<int>(bytes.size()),
                 bytes.data());
  };
  impl_->child = process::spawn(std::move(options));
  return impl_->child != nullptr;
}

void StdioTransport::stop() {
  if (!impl_ || !impl_->child)
    return;
  impl_->child->stop();
  impl_->child.reset();
}

bool StdioTransport::send(std::string_view payload) {
  if (!impl_->child)
    return false;
  return impl_->child->write(encode_frame(payload));
}

std::vector<std::string> StdioTransport::poll() {
  std::lock_guard lock(impl_->frames_mtx);
  std::vector<std::string> out;
  out.reserve(impl_->frames.size());
  while (!impl_->frames.empty()) {
    out.push_back(std::move(impl_->frames.front()));
    impl_->frames.pop_front();
  }
  return out;
}

bool StdioTransport::alive() const {
  return impl_->child && impl_->child->alive();
}

int StdioTransport::exit_code() const {
  return impl_->child ? impl_->child->exit_code() : -1;
}

std::unique_ptr<Transport> make_stdio_transport() {
  return std::make_unique<StdioTransport>();
}

} // namespace otter::lsp
