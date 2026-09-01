#ifndef THREADPOOL_H
#define THREADPOOL_H

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

/*
Fixed-size worker pool for blocking work (the LLM HTTP calls), so the bus
thread never blocks on the network.

Threading contract:
- enqueue() is thread-safe and may be called from any thread.
- shutdown() and the destructor MUST be called from a single owning thread
  only — never concurrently from two threads, and never from inside a job
  running on this pool (would cause self-join deadlock).

Shutdown semantics: jobs already running finish; jobs still queued are
discarded; enqueue() after shutdown() has started returns false and
discards the job without running it — callers that need to know a job
never ran (so they can report that back, rather than leaving something
waiting on it forever) should check the return value. shutdown() must run
before any object captured by a queued job is destroyed.

IMPORTANT: enqueue() returning true is NOT a promise that the job will run
to completion — it only means the job was accepted into the queue at that
moment. A job can be accepted and then still be one of the "queued ones"
that shutdown() discards moments later, if shutdown() is called (from
another thread) before a worker picks it up. There is no callback or
return value telling the caller this happened — the job simply never runs,
and nothing it would have called (e.g. a result-delivery callback) ever
fires. This is a real, currently-unguarded gap: a caller whose state
machine depends on that job's completion (e.g. an agent that goes Working
and waits for a callback) can be left waiting forever if this exact race
is hit — generation stamping (see AgentNode) only discards a stale result
that WAS delivered; it cannot help when nothing is delivered at all.
*/
class ThreadPool {
public:
    explicit ThreadPool(std::size_t threadCount);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    //thread-safe; discarded (returns false) if shutdown has started,
    //otherwise queued and returns true.
    bool enqueue(std::function<void()> job);

    //Idempotent: finish in-flight jobs, drop queued ones, join all workers.
    //Single-owner thread only: must not be called concurrently or from
    //within a job. See class-level threading contract above.
    void shutdown();

private:
    void worker_loop();

    std::vector<std::thread> workers;
    std::deque<std::function<void()>> jobs;
    std::mutex poolMutex;
    std::condition_variable poolCv;
    bool stopping = false;
};

#endif
