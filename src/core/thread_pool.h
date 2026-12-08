#pragma once
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// Minimal fork-join pool for data-parallel loops (the solver's hot loops).
// parallel_for blocks the caller until every chunk is done; the caller works too.
class ThreadPool {
public:
    explicit ThreadPool(unsigned workers = 0);
    ~ThreadPool();
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    unsigned size() const { return unsigned(threads_.size()) + 1; }

    // Calls fn(begin, end, chunkIndex) over [0, n) split into size() chunks.
    void parallel_for(size_t n, const std::function<void(size_t, size_t, unsigned)>& fn);

private:
    void worker(unsigned idx);

    std::vector<std::thread> threads_;
    std::mutex mu_;
    std::condition_variable cv_, doneCv_;
    const std::function<void(size_t, size_t, unsigned)>* job_ = nullptr;
    size_t n_ = 0;
    unsigned generation_ = 0;
    unsigned pending_ = 0;
    bool stop_ = false;
};
