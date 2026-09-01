#include "../include/ThreadPool.h"

ThreadPool::ThreadPool(std::size_t threadCount){
    if (threadCount == 0){
        threadCount = 1;
    }
    workers.reserve(threadCount);
    for (std::size_t i = 0; i < threadCount; ++i){
        workers.emplace_back(&ThreadPool::worker_loop, this);
    }
}

ThreadPool::~ThreadPool(){
    shutdown();
}

bool ThreadPool::enqueue(std::function<void()> job){
    {
        std::lock_guard<std::mutex> lock(poolMutex);
        if (stopping){
            return false;
        }
        jobs.push_back(std::move(job));
    }
    poolCv.notify_one();
    return true;
}

void ThreadPool::shutdown(){
    {
        std::lock_guard<std::mutex> lock(poolMutex);
        stopping = true;
        jobs.clear();
    }
    poolCv.notify_all();
    for (std::thread& worker : workers){
        if (worker.joinable()){
            worker.join();
        }
    }
    workers.clear();
}

void ThreadPool::worker_loop(){
    while (true){
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lock(poolMutex);
            poolCv.wait(lock, [this]{ return stopping || !jobs.empty(); });
            if (stopping){
                return;
            }
            job = std::move(jobs.front());
            jobs.pop_front();
        }
        job();
    }
}
