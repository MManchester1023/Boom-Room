#include "core/thread_pool.h"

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

void ThreadPool::parallel_for(size_t n, const std::function<void(size_t, size_t, unsigned)>& fn) {
    if (n == 0) return;
    unsigned parts = size();
    if (n < 2048 || parts == 1) {
        fn(0, n, 0);
        return;
    }
    {
        std::lock_guard lk(mu_);
        job_ = &fn;
        n_ = n;
        pending_ = unsigned(threads_.size());
        ++generation_;
    }
    cv_.notify_all();
    size_t b, e;
    chunk_range(n, parts, 0, b, e);
    fn(b, e, 0);
    std::unique_lock lk(mu_);
    doneCv_.wait(lk, [this] { return pending_ == 0; });
    job_ = nullptr;
}

void ThreadPool::worker(unsigned idx) {
    unsigned seen = 0;
    for (;;) {
        const std::function<void(size_t, size_t, unsigned)>* job;
        size_t n;
        {
            std::unique_lock lk(mu_);
            cv_.wait(lk, [&] { return stop_ || generation_ != seen; });
            if (stop_) return;
            seen = generation_;
            job = job_;
            n = n_;
        }
        size_t b, e;
        chunk_range(n, size(), idx, b, e);
        if (b < e) (*job)(b, e, idx);
        {
            std::lock_guard lk(mu_);
            if (--pending_ == 0) doneCv_.notify_one();
        }
    }
}
