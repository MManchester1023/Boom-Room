#include "core/thread_pool.h"

#include <chrono>
#include <immintrin.h>

namespace {
// How long an idle worker keeps polling for the next job before it sleeps.
constexpr auto kSpin = std::chrono::microseconds(300);
}

ThreadPool::ThreadPool(unsigned workers) {
    if (workers == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        workers = hw > 2 ? hw - 2 : 1;  // leave room for the render and sim threads
    }
    for (unsigned i = 0; i < workers; ++i) threads_.emplace_back([this, i] { worker(i + 1); });
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
}

static void chunk_range(size_t n, unsigned parts, unsigned i, size_t& b, size_t& e) {
    b = n * i / parts;
    e = n * (i + 1) / parts;
}

void ThreadPool::parallel_for(size_t n, const std::function<void(size_t, size_t, unsigned)>& fn, size_t minItems) {
    if (n == 0) return;
    unsigned parts = size();
    if (n < minItems || parts == 1) {
        fn(0, n, 0);
        return;
    }
    job_ = &fn;
    n_ = n;
    pending_.store(unsigned(threads_.size()), std::memory_order_relaxed);
    generation_.fetch_add(1, std::memory_order_seq_cst);  // publishes job_ and n_
    if (sleepers_.load(std::memory_order_seq_cst) > 0) {
        std::lock_guard lk(mu_);
        cv_.notify_all();
    }
    size_t b, e;
    chunk_range(n, parts, 0, b, e);
    fn(b, e, 0);
    while (pending_.load(std::memory_order_acquire) != 0) _mm_pause();
}

void ThreadPool::worker(unsigned idx) {
    unsigned seen = 0;
    for (;;) {
        // Spin for a while, then sleep until the next job.
        const auto until = std::chrono::steady_clock::now() + kSpin;
        int polls = 0;
        while (generation_.load(std::memory_order_acquire) == seen && !stop_.load(std::memory_order_relaxed)) {
            _mm_pause();
            if (++polls % 64 == 0 && std::chrono::steady_clock::now() > until) {
                std::unique_lock lk(mu_);
                sleepers_.fetch_add(1, std::memory_order_seq_cst);
                cv_.wait(lk, [&] { return stop_.load() || generation_.load(std::memory_order_seq_cst) != seen; });
                sleepers_.fetch_sub(1, std::memory_order_relaxed);
                break;
            }
        }
        if (stop_.load()) return;
        seen = generation_.load(std::memory_order_acquire);
        size_t b, e;
        chunk_range(n_, size(), idx, b, e);
        if (b < e) (*job_)(b, e, idx);
        pending_.fetch_sub(1, std::memory_order_acq_rel);
    }
}
