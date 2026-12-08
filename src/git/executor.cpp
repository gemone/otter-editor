#include "git/executor.h"

#include "log/log.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

namespace otter::git {

namespace {

const otter::log::Logger log_ = {};

struct Job {
  std::uint64_t id = 0;
  std::filesystem::path repo;
  std::vector<std::string> args;
  std::string shell_line; // non-empty = the shell path (custom commands)
  std::chrono::milliseconds timeout{0};
  // Non-null = a caller task (parsing, slot writes) run on the lane worker;
  // it takes precedence over the argv/shell fields.
  std::function<void(std::stop_token)> task;
};

} // namespace

struct Executor::Impl {
  struct Lane_worker {
    std::deque<Job> queue; // guarded by mutex
    mutable std::mutex mutex;
    std::condition_variable cv;
    bool stopping = false;
    // Declared last: its destructor joins the lane before the queue above
    // is destroyed.
    std::jthread thread;
  };

  std::atomic<std::uint64_t> next_id{1};
  // The result storage precedes the lanes on purpose: destruction is
  // reverse order, so the workers (which append here on the way out, e.g.
  // a cancelled result during shutdown) are joined before this vector and
  // its mutex are destroyed.
  std::mutex finished_mutex;
  std::vector<Finished> finished; // guarded by finished_mutex
  Lane_worker local;
  Lane_worker network;

  Impl() {
    local.thread =
        std::jthread([this](std::stop_token stop) { loop(local, stop); });
    network.thread =
        std::jthread([this](std::stop_token stop) { loop(network, stop); });
  }

  ~Impl() { shutdown(); }

  void shutdown() {
    for (Lane_worker *worker : {&local, &network}) {
      {
        std::lock_guard lock(worker->mutex);
        worker->stopping = true;
      }
      worker->thread.request_stop(); // a running job sees it within one poll
      worker->cv.notify_all();
    }
    // Join here so shutdown() has really stopped the lanes; a queued-but-
    // unstarted job is dropped, never run. A task that blocks must poll its
    // stop token, or this join waits for it.
    for (Lane_worker *worker : {&local, &network}) {
      if (worker->thread.joinable())
        worker->thread.join();
    }
  }

  void loop(Lane_worker &worker, std::stop_token stop) {
    for (;;) {
      Job job;
      {
        std::unique_lock lock(worker.mutex);
        worker.cv.wait(
            lock, [&] { return worker.stopping || !worker.queue.empty(); });
        if (worker.stopping)
          return;
        job = std::move(worker.queue.front());
        worker.queue.pop_front();
      }
      if (job.task) {
        // A throwing task must never kill the lane: report and keep the
        // worker alive for the next job.
        try {
          job.task(stop);
        } catch (const std::exception &error) {
          log_.error("git lane task threw: {}", error.what());
        } catch (...) {
          log_.error("git lane task threw a non-standard exception");
        }
        continue; // tasks publish through their own slot, not Finished
      }
      Command_result result =
          job.shell_line.empty()
              ? run(job.repo, job.args, job.timeout, stop)
              : run_shell(job.repo, job.shell_line, job.timeout, stop);
      {
        std::lock_guard lock(finished_mutex);
        finished.push_back(Finished{job.id, std::move(result)});
      }
    }
  }
};

Executor::Executor() : impl_(std::make_unique<Impl>()) {}
Executor::~Executor() = default;

std::uint64_t Executor::submit(Lane lane, std::filesystem::path repo,
                               std::vector<std::string> args,
                               std::chrono::milliseconds timeout) {
  Impl::Lane_worker &worker = lane == Lane::network ? impl_->network : impl_->local;
  Job job;
  job.id = impl_->next_id.fetch_add(1, std::memory_order_relaxed);
  job.repo = std::move(repo);
  job.args = std::move(args);
  job.timeout = timeout;
  const std::uint64_t id = job.id;
  {
    std::lock_guard lock(worker.mutex);
    worker.queue.push_back(std::move(job));
  }
  worker.cv.notify_one();
  return id;
}

std::uint64_t Executor::submit_shell(Lane lane, std::filesystem::path repo,
                                     std::string command_line,
                                     std::chrono::milliseconds timeout) {
  Impl::Lane_worker &worker = lane == Lane::network ? impl_->network : impl_->local;
  Job job;
  job.id = impl_->next_id.fetch_add(1, std::memory_order_relaxed);
  job.repo = std::move(repo);
  job.shell_line = std::move(command_line);
  job.timeout = timeout;
  const std::uint64_t id = job.id;
  {
    std::lock_guard lock(worker.mutex);
    worker.queue.push_back(std::move(job));
  }
  worker.cv.notify_one();
  return id;
}

std::uint64_t Executor::submit_task(
    Lane lane, std::function<void(std::stop_token)> task) {
  Impl::Lane_worker &worker =
      lane == Lane::network ? impl_->network : impl_->local;
  Job job;
  job.id = impl_->next_id.fetch_add(1, std::memory_order_relaxed);
  job.task = std::move(task);
  const std::uint64_t id = job.id;
  {
    std::lock_guard lock(worker.mutex);
    worker.queue.push_back(std::move(job));
  }
  worker.cv.notify_one();
  return id;
}

void Executor::shutdown() { impl_->shutdown(); }

std::vector<Finished> Executor::take_finished() {
  std::vector<Finished> out;
  std::lock_guard lock(impl_->finished_mutex);
  out.swap(impl_->finished);
  return out;
}

std::size_t Executor::queued(Lane lane) const {
  const Impl::Lane_worker &worker =
      lane == Lane::network ? impl_->network : impl_->local;
  std::lock_guard lock(worker.mutex);
  return worker.queue.size();
}

} // namespace otter::git
