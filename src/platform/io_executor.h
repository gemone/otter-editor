// A fixed pool for background I/O (the Windows I/O document's step 8).
//
// This carries only work with no ordering relation to other work: hash
// computation, file prefetch, session enumeration. Anything that needs
// strict order or mutual exclusion (the undo journal's writer, git's local
// lane) keeps its own single worker — a shared pool would silently reorder
// it.
//
// Two result channels, because the two consumers differ:
//   submit            -> std::future, for callers that join inline;
//   submit_with_callback -> the work runs on the pool, the callback runs on
//                        the main thread inside tick(), for UI updates.
// tick() swaps the callback queue before running it, so a callback may
// submit more work without deadlocking.
//
// Shutdown: wait_all() blocks until queued and running tasks finish; the
// destructor stops the pool and joins. Callers must wait_all() (and tick())
// before tearing down the objects their callbacks touch.

#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace otter::platform {

class Io_executor {
public:
  static Io_executor &instance();

  // Cheapest submission: the task runs on a pool thread.
  template <typename F>
  auto submit(F &&function) -> std::future<std::invoke_result_t<F>> {
    using Result_type = std::invoke_result_t<F>;
    auto task = std::make_shared<std::packaged_task<Result_type()>>(
        std::forward<F>(function));
    std::future<Result_type> future = task->get_future();
    enqueue([task] { (*task)(); });
    return future;
  }

  // work on a pool thread; on_main_thread on the thread that calls tick().
  void submit_with_callback(std::function<void()> work,
                            std::function<void()> on_main_thread);

  // Main thread: run every callback queued since the last tick.
  void tick();

  // Blocks until every submitted task has finished (including tasks they
  // submitted themselves). Call before dismantling state they touch.
  void wait_all();

  std::size_t queued() const;

  ~Io_executor();
  Io_executor(const Io_executor &) = delete;
  Io_executor &operator=(const Io_executor &) = delete;

private:
  Io_executor();

  void enqueue(std::function<void()> task);
  void worker_loop();

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable idle_cv_;
  std::deque<std::function<void()>> queue_;
  std::size_t outstanding_ = 0; // queued + running tasks
  bool stopping_ = false;

  std::mutex callback_mutex_;
  std::deque<std::function<void()>> main_callbacks_;

  std::vector<std::thread> workers_;
};

} // namespace otter::platform
