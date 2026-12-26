// Two ways to hand work to another thread: Worker is a thread of its own, and
// Loop brings work to a kj event loop.

#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <kj/async.h>

namespace revenant::gateway {

// A thread that runs what it is given in order.
class Worker {
public:
    Worker() : thread_([this] { run(); }) {}
    ~Worker() { stop(); }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    void post(std::function<void()> task)
    {
        {
            const std::lock_guard lock(mutex_);
            if (stopping_) {
                return;
            }
            tasks_.push_back(std::move(task));
        }
        wake_.notify_all();
    }

    // Finishes what is running, drops the rest, and takes no more.
    void stop()
    {
        std::deque<std::function<void()>> dropped;
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
            dropped.swap(tasks_);
        }
        wake_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void run()
    {
        std::unique_lock lock(mutex_);
        while (true) {
            wake_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
            if (stopping_) {
                return;
            }
            auto task = std::move(tasks_.front());
            tasks_.pop_front();
            lock.unlock();
            task();
            task = nullptr;  // what it captured goes outside the lock
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> tasks_;
    bool stopping_ = false;
    std::thread thread_;
};

// Runs tasks from any thread on the thread whose event loop is in run().
class Loop {
public:
    void post(std::function<void()> task)
    {
        kj::Own<kj::CrossThreadPromiseFulfiller<void>> wake;
        {
            const std::lock_guard lock(mutex_);
            if (closed_) {
                return;
            }
            tasks_.push_back(std::move(task));
            wake = kj::mv(waiting_);
        }
        if (wake.get() != nullptr) {
            wake->fulfill();
        }
    }

    // Never ends. One at a time.
    [[nodiscard]] kj::Promise<void> run()
    {
        drain();
        auto paf = kj::newPromiseAndCrossThreadFulfiller<void>();
        {
            const std::lock_guard lock(mutex_);
            if (!tasks_.empty()) {
                paf.fulfiller->fulfill();
            } else {
                waiting_ = kj::mv(paf.fulfiller);
            }
        }
        return paf.promise.then([this] { return run(); });
    }

    // Drops what waits and whatever comes later. On the loop's thread.
    void close()
    {
        std::deque<std::function<void()>> dropped;
        const std::lock_guard lock(mutex_);
        closed_ = true;
        dropped.swap(tasks_);
    }

private:
    void drain()
    {
        while (true) {
            std::deque<std::function<void()>> batch;
            {
                const std::lock_guard lock(mutex_);
                batch.swap(tasks_);
            }
            if (batch.empty()) {
                return;
            }
            for (auto& task : batch) {
                task();
            }
        }
    }

    std::mutex mutex_;
    std::deque<std::function<void()>> tasks_;
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> waiting_;
    bool closed_ = false;
};

}  // namespace revenant::gateway
