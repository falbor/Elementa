#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <emmintrin.h>
#endif

namespace sim {

namespace detail {
inline void cpuRelax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) && !defined(_MSC_VER)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}
} // namespace detail

class ThreadPool {
public:
    explicit ThreadPool(unsigned requestedThreads = 0) {
        unsigned hw = requestedThreads > 0 ? requestedThreads : std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        const unsigned totalThreads = std::clamp(hw, 1u, 64u);
        const unsigned workersCount = totalThreads > 1 ? totalThreads - 1 : 0;
        const unsigned hwConcurrency = std::max(1u, std::thread::hardware_concurrency());
        m_oversubscribed = totalThreads > hwConcurrency;

        m_workers.reserve(workersCount);
        for (unsigned i = 0; i < workersCount; ++i) {
            m_workers.emplace_back([this]() { workerLoop(); });
        }
    }

    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop.store(true, std::memory_order_seq_cst);
            m_epoch.fetch_add(1, std::memory_order_seq_cst);
            m_cvStart.notify_all();
        }
        for (auto &t : m_workers) {
            if (t.joinable()) t.join();
        }
    }

    ThreadPool(const ThreadPool &) = delete;
    ThreadPool &operator=(const ThreadPool &) = delete;

    unsigned totalThreads() const noexcept { return static_cast<unsigned>(m_workers.size()) + 1u; }

    template <typename Fn> void parallelFor(int begin, int end, Fn &&fn) {
        const int count = end - begin;
        if (count <= 0) return;

        if (m_workers.empty() || count < 16) {
            fn(begin, end);
            return;
        }

        const int total = static_cast<int>(totalThreads());
        const int chunks = (count >= total * 4) ? std::min(count, total * 4) : std::min(total, count);

        auto adapter = [](void *ctx, int s, int e) { (*static_cast<std::remove_reference_t<Fn> *>(ctx))(s, e); };

        m_taskFn = adapter;
        m_taskCtx = static_cast<void *>(&fn);
        m_begin = begin;
        m_end = end;
        m_chunks = chunks;
        m_nextChunk.store(1, std::memory_order_relaxed); // Chunk 0 executed by caller
        m_activeWorkers.store(static_cast<int>(m_workers.size()), std::memory_order_seq_cst);
        m_epoch.fetch_add(1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (m_sleepingWorkers.load(std::memory_order_seq_cst) > 0) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_cvStart.notify_all();
        }

        // Caller executes chunk 0 and steals any remaining dynamic chunks
        executeChunk(0, begin, end, chunks, adapter, m_taskCtx);
        while (true) {
            const int c = m_nextChunk.fetch_add(1, std::memory_order_relaxed);
            if (c >= chunks) break;
            executeChunk(c, begin, end, chunks, adapter, m_taskCtx);
        }

        if (!m_oversubscribed) {
            for (int spin = 0; spin < 1024; ++spin) {
                if (m_activeWorkers.load(std::memory_order_seq_cst) == 0) {
                    m_taskFn = nullptr;
                    m_taskCtx = nullptr;
                    return;
                }
                detail::cpuRelax();
            }
        }

        if (m_activeWorkers.load(std::memory_order_seq_cst) != 0) {
            std::unique_lock<std::mutex> lock(m_doneMutex);
            m_callerWaiting.store(true, std::memory_order_seq_cst);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            m_cvDone.wait(lock, [this]() { return m_activeWorkers.load(std::memory_order_seq_cst) == 0; });
            m_callerWaiting.store(false, std::memory_order_seq_cst);
        }
        m_taskFn = nullptr;
        m_taskCtx = nullptr;
    }

private:
    using TaskFn = void (*)(void *, int, int);

    static void executeChunk(int chunkIdx, int begin, int end, int chunks, TaskFn fn, void *ctx) {
        const int64_t count = static_cast<int64_t>(end) - static_cast<int64_t>(begin);
        const int start = begin + static_cast<int>((static_cast<int64_t>(chunkIdx) * count) / chunks);
        const int stop = begin + static_cast<int>((static_cast<int64_t>(chunkIdx + 1) * count) / chunks);
        if (start < stop) {
            fn(ctx, start, stop);
        }
    }

    void workerLoop() {
        uint64_t seenEpoch = 0;
        while (true) {
            if (m_stop.load(std::memory_order_seq_cst)) return;
            uint64_t curEpoch = m_epoch.load(std::memory_order_seq_cst);
            if (curEpoch == seenEpoch && !m_oversubscribed) {
                for (int spin = 0; spin < 512; ++spin) {
                    if (m_stop.load(std::memory_order_seq_cst)) return;
                    curEpoch = m_epoch.load(std::memory_order_seq_cst);
                    if (curEpoch != seenEpoch) break;
                    detail::cpuRelax();
                }
            }

            if (curEpoch == seenEpoch) {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_sleepingWorkers.fetch_add(1, std::memory_order_seq_cst);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                m_cvStart.wait(lock, [this, seenEpoch]() {
                    return m_stop.load(std::memory_order_seq_cst) ||
                           m_epoch.load(std::memory_order_seq_cst) != seenEpoch;
                });
                m_sleepingWorkers.fetch_sub(1, std::memory_order_relaxed);
                if (m_stop.load(std::memory_order_seq_cst)) return;
                curEpoch = m_epoch.load(std::memory_order_seq_cst);
            }
            if (m_stop.load(std::memory_order_seq_cst)) return;

            seenEpoch = curEpoch;
            const TaskFn fn = m_taskFn;
            void *const ctx = m_taskCtx;
            const int begin = m_begin;
            const int end = m_end;
            const int chunks = m_chunks;

            if (fn) {
                while (true) {
                    const int c = m_nextChunk.fetch_add(1, std::memory_order_relaxed);
                    if (c >= chunks) break;
                    executeChunk(c, begin, end, chunks, fn, ctx);
                }
            }

            if (m_activeWorkers.fetch_sub(1, std::memory_order_seq_cst) == 1) {
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (m_callerWaiting.load(std::memory_order_seq_cst)) {
                    std::lock_guard<std::mutex> lock(m_doneMutex);
                    m_cvDone.notify_one();
                }
            }
        }
    }

    std::vector<std::thread> m_workers;
    std::mutex m_mutex;
    std::condition_variable m_cvStart;
    std::mutex m_doneMutex;
    std::condition_variable m_cvDone;

    TaskFn m_taskFn = nullptr;
    void *m_taskCtx = nullptr;
    int m_begin = 0;
    int m_end = 0;
    int m_chunks = 0;
    bool m_oversubscribed = false;

    alignas(64) std::atomic<uint64_t> m_epoch{0};
    alignas(64) std::atomic<int> m_nextChunk{0};
    alignas(64) std::atomic<int> m_activeWorkers{0};
    alignas(64) std::atomic<int> m_sleepingWorkers{0};
    alignas(64) std::atomic<bool> m_callerWaiting{false};
    alignas(64) std::atomic<bool> m_stop{false};
};

} // namespace sim
