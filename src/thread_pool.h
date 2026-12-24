#ifndef IMAGELOADER_THREAD_POOL_H
#define IMAGELOADER_THREAD_POOL_H

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace imageloader
{
    // One fixed worker pool per Session. Jobs must own everything they touch
    // (capture shared_ptr, never the Session): the destructor joins the workers
    // before the pool itself goes away, but a job may already have been queued
    // by another thread.
    //
    // The pool exists so the sandbox call thread never decodes: READ_VIEW hands
    // its tile misses over through RunParallel and PREFETCH queues work instead
    // of blocking the invoke path.
    class ThreadPool
    {
    public:
        // 0 picks a default derived from hardware_concurrency (1..8 workers).
        explicit ThreadPool(uint32_t workers = 0);
        ~ThreadPool();

        ThreadPool(const ThreadPool&) = delete;
        ThreadPool& operator=(const ThreadPool&) = delete;

        uint32_t WorkerCount() const { return worker_count_; }

        // Returns false when the pool is already shutting down; the caller is
        // then responsible for running the job inline or reporting the error.
        bool Post(std::function<void()> task);

        // Runs body(0..count-1) and blocks until every index finished.
        // Exceptions are re-thrown on the calling thread. Called from a pool
        // worker (nested use) the body runs inline to avoid a self deadlock.
        void RunParallel(uint32_t count, const std::function<void(uint32_t)>& body);

    private:
        void WorkerLoop();

        std::vector<std::thread> workers_;
        std::deque<std::function<void()>> tasks_;
        std::mutex mutex_;
        std::condition_variable work_cv_;
        bool stopping_ = false;
        uint32_t worker_count_ = 0;
    };

    uint32_t DefaultWorkerCount();
} // namespace imageloader

#endif // IMAGELOADER_THREAD_POOL_H
