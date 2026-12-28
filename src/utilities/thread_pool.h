#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <functional>
#include <memory>
#include <semaphore>
#include <thread>
#include <type_traits>
#include <vector>

/* Barrier thread pool with dynamic load balancing.

   Work is split into many small chunks and every thread (the workers AND the calling thread) pulls the next
   chunk from a shared atomic counter. A thread that gets a cheap chunk just takes another one, so uneven
   per-item cost (dense vs empty grid cells) no longer leaves threads idle waiting for the slowest one.

   Preferred API:   pool.parallel_for(count, grain, [&](int begin, int end) { ... });
   Old API kept:    set_jobs(jobs); run_and_wait();   (each job is one chunk; make MORE jobs than threads)

   Because the calling thread also works, construct the pool with (hardware_threads - 1) workers.
   One caller at a time: do not call parallel_for / run_and_wait concurrently from two threads. */
class BarrierThreadPool
{
    using RangeFn = void (*)(void* ctx, int begin, int end);

    struct Worker
    {
        std::binary_semaphore wake{ 0 };
        std::thread thread;
    };

    std::vector<std::unique_ptr<Worker>> workers_;

    // Description of the current run. Written by the caller before waking workers
    // (the semaphore release/acquire makes it visible), read-only while running.
    RangeFn fn_ = nullptr;
    void* ctx_ = nullptr;
    int count_ = 0;
    int grain_ = 1;

    const std::vector<std::function<void()>>* jobs_ = nullptr; // for the set_jobs / run_and_wait API

    alignas(64) std::atomic<int> next_{ 0 };     // next unclaimed index; hammered by every thread
    alignas(64) std::atomic<int> active_{ 0 };   // helper workers still inside the current run
    std::binary_semaphore done_{ 0 };
    std::atomic<bool> stop_{ false };

    void run_chunks()
    {
        for (;;)
        {
            const int begin = next_.fetch_add(grain_, std::memory_order_relaxed);
            if (begin >= count_)
                break;
            fn_(ctx_, begin, std::min(begin + grain_, count_));
        }
    }

    void dispatch(RangeFn fn, void* ctx, int count, int grain)
    {
        if (count <= 0)
            return; // nothing to do (the old pool deadlocked here)
        if (grain < 1)
            grain = 1;

        const int chunks = (count + grain - 1) / grain;
        const int helpers = std::min(static_cast<int>(workers_.size()), chunks - 1);

        fn_ = fn;
        ctx_ = ctx;
        count_ = count;
        grain_ = grain;
        next_.store(0, std::memory_order_relaxed);

        if (helpers > 0)
        {
            active_.store(helpers, std::memory_order_relaxed);
            for (int i = 0; i < helpers; ++i)
                workers_[i]->wake.release();
        }

        run_chunks(); // the calling thread works too instead of sleeping

        if (helpers > 0)
            done_.acquire();
    }

public:
    BarrierThreadPool() = default;

    explicit BarrierThreadPool(int n)
    {
        workers_.reserve(n > 0 ? n : 0);
        for (int i = 0; i < n; ++i)
        {
            auto& w = workers_.emplace_back(std::make_unique<Worker>());
            w->thread = std::thread([this, &worker = *w]
                {
                    while (true)
                    {
                        worker.wake.acquire();
                        if (stop_.load(std::memory_order_acquire))
                            return;

                        run_chunks();

                        if (active_.fetch_sub(1, std::memory_order_acq_rel) == 1)
                            done_.release();
                    }
                });
        }
    }

    BarrierThreadPool(const BarrierThreadPool&) = delete;
    BarrierThreadPool& operator=(const BarrierThreadPool&) = delete;

    ~BarrierThreadPool()
    {
        stop_.store(true, std::memory_order_release);

        for (auto& worker : workers_)
            worker->wake.release();

        for (auto& worker : workers_)
            if (worker->thread.joinable())
                worker->thread.join();
    }

    // fn(begin, end) is called on disjoint [begin, end) ranges covering [0, count), `grain` items at a time.
    // Rule of thumb: grain = max(1, count / (threads * 8)). Use a smaller grain when item cost is very uneven.
    template <class F>
    void parallel_for(int count, int grain, F&& fn)
    {
        using Fn = std::remove_reference_t<F>;
        dispatch(
            [](void* ctx, int begin, int end) { (*static_cast<Fn*>(ctx))(begin, end); },
            const_cast<void*>(static_cast<const void*>(std::addressof(fn))),
            count, grain);
    }

    // ---- old API, same behaviour as before except jobs are now pulled dynamically ----
    // The vector must outlive every run_and_wait() call. Any number of jobs is fine; more jobs than threads balances better.
    void set_jobs(const std::vector<std::function<void()>>& jobs) { jobs_ = &jobs; }

    void run_and_wait()
    {
        if (jobs_ == nullptr)
            return;
        const auto& jobs = *jobs_;
        parallel_for(static_cast<int>(jobs.size()), 1, [&jobs](int begin, int) { jobs[begin](); });
    }

    [[nodiscard]] int worker_count() const { return static_cast<int>(workers_.size()); }
};