#include "thread_pool.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <utility>

namespace imageloader
{
    namespace
    {
        // Marks pool workers so RunParallel can degrade to an inline loop
        // instead of waiting for workers that are all blocked in RunParallel.
        thread_local bool g_isPoolWorker = false;
    } // namespace

    uint32_t DefaultWorkerCount()
    {
        const unsigned hw = std::thread::hardware_concurrency();
        const uint32_t spare = hw > 2u ? hw - 1u : 1u;
        return std::max(1u, std::min(spare, 8u));
    }

    ThreadPool::ThreadPool(uint32_t workers)
    {
        worker_count_ = workers == 0 ? DefaultWorkerCount()
                                     : std::min(workers, 32u);
        workers_.reserve(worker_count_);
        for (uint32_t i = 0; i < worker_count_; ++i)
        {
            workers_.emplace_back([this]() { WorkerLoop(); });
        }
    }

    ThreadPool::~ThreadPool()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        work_cv_.notify_all();
        for (std::thread& worker : workers_)
        {
            if (worker.joinable())
                worker.join();
        }
    }

    bool ThreadPool::Post(std::function<void()> task)
    {
        if (!task)
            return false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_)
                return false;
            tasks_.push_back(std::move(task));
        }
        work_cv_.notify_one();
        return true;
    }

    void ThreadPool::WorkerLoop()
    {
        g_isPoolWorker = true;
        for (;;)
        {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                work_cv_.wait(lock, [this]() { return stopping_ || !tasks_.empty(); });
                if (tasks_.empty())
                {
                    if (stopping_)
                        return;
                    continue;
                }
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
        }
    }

    void ThreadPool::RunParallel(uint32_t count,
        const std::function<void(uint32_t)>& body)
    {
        if (count == 0 || !body)
            return;
        if (worker_count_ == 0 || g_isPoolWorker)
        {
            for (uint32_t i = 0; i < count; ++i)
                body(i);
            return;
        }

        struct State
        {
            std::mutex mutex;
            std::condition_variable cv;
            uint32_t done = 0;
            std::exception_ptr error;
            bool stop = false;
        };
        auto state = std::make_shared<State>();

        auto runOne = [&body, state](uint32_t index, bool allowThrow) {
            if (!state->stop)
            {
                try
                {
                    body(index);
                }
                catch (...)
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (!state->error)
                        state->error = std::current_exception();
                    state->stop = true;
                    if (allowThrow)
                        throw;
                }
            }
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                ++state->done;
            }
            state->cv.notify_one();
        };

        uint32_t posted = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (Post([runOne, i]() { runOne(i, false); }))
            {
                ++posted;
                continue;
            }
            break;
        }
        // Pool shutting down or the queue refused work: finish the remainder on
        // this thread so the caller always gets a complete result.
        for (uint32_t i = posted; i < count; ++i)
            runOne(i, false);

        std::unique_lock<std::mutex> lock(state->mutex);
        state->cv.wait(lock, [&state, count]() { return state->done == count; });
        const std::exception_ptr error = state->error;
        lock.unlock();
        if (error)
            std::rethrow_exception(error);
    }
} // namespace imageloader
