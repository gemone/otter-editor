#include "platform/io_executor.h"

#include "platform/config.h"

namespace otter::platform {

Io_executor &Io_executor::instance() {
  static Io_executor executor;
  return executor;
}

Io_executor::Io_executor() {
  workers_.reserve(limits::k_io_executor_threads);
  for (std::size_t index = 0; index < limits::k_io_executor_threads; ++index)
    workers_.emplace_back([this] { worker_loop(); });
}

Io_executor::~Io_executor() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  cv_.notify_all();
  // Workers drain the queue before exiting, so no submitted future is left
  // unfulfilled once the pool is gone.
  for (std::thread &worker : workers_)
    worker.join();
}

void Io_executor::enqueue(std::function<void()> task) {
  {
    std::lock_guard lock(mutex_);
    if (!stopping_) {
      queue_.push_back(std::move(task));
      ++outstanding_;
      cv_.notify_one();
      return;
    }
  }
  // Shutdown already began (a task raced the destructor): run inline
  // instead of stranding its future forever.
  task();
}

void Io_executor::worker_loop() {
  for (;;) {
    std::function<void()> task;
    {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty())
        return; // stopping and drained
      task = std::move(queue_.front());
      queue_.pop_front();
    }
    task();
    {
      std::lock_guard lock(mutex_);
      if (--outstanding_ == 0)
        idle_cv_.notify_all();
    }
  }
}

void Io_executor::submit_with_callback(std::function<void()> work,
                                       std::function<void()> on_main_thread) {
  submit([this, work = std::move(work),
          on_main_thread = std::move(on_main_thread)]() mutable {
    work();
    std::lock_guard lock(callback_mutex_);
    main_callbacks_.push_back(std::move(on_main_thread));
  });
}

void Io_executor::tick() {
  std::deque<std::function<void()>> ready;
  {
    std::lock_guard lock(callback_mutex_);
    ready.swap(main_callbacks_);
  }
  // Run outside the lock: a callback may submit work or queue another
  // callback.
  while (!ready.empty()) {
    ready.front()();
    ready.pop_front();
  }
}

void Io_executor::wait_all() {
  std::unique_lock lock(mutex_);
  idle_cv_.wait(lock, [this] { return outstanding_ == 0; });
}

std::size_t Io_executor::queued() const {
  std::lock_guard lock(mutex_);
  return queue_.size();
}

} // namespace otter::platform
