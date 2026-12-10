#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// Minimal fork-join pool for data-parallel loops (the solver's hot loops).
// parallel_for blocks the caller until every chunk is done; the caller works too.
// Workers spin briefly between jobs before sleeping, because the solver issues many
// short loops back to back and waking a sleeping thread costs more than a small loop.
class ThreadPool {
public:
    explicit ThreadPool(unsigned workers = 0);
    ~ThreadPool();
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    unsigned size() const { return unsigned(threads_.size()) + 1; }

    // Calls fn(begin, end, chunkIndex) over [0, n) split into size() chunks. Runs on the
    // caller alone when n < minItems (cheap items are not worth the hand-off).
    void parallel_for(size_t n, const std::function<void(size_t, size_t, unsigned)>& fn, size_t minItems = 2048);

private:
    void worker(unsigned idx);

    std::vector<std::thread> threads_;
    std::mutex mu_;
    std::condition_variable cv_;
    const std::function<void(size_t, size_t, unsigned)>* job_ = nullptr;
    size_t n_ = 0;
    std::atomic<unsigned> generation_{0};
    std::atomic<unsigned> pending_{0};
    std::atomic<unsigned> sleepers_{0};
    std::atomic<bool> stop_{false};
};
