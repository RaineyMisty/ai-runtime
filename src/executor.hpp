#pragma once
#include "routing.hpp"
#include <condition_variable>
#include <future>
#include <mutex>
#include <queue>
#include <thread>
namespace rt {
// The scheduler owns all per-domain permits. Workers never touch SQLite.
class Executor {
    using Job = std::packaged_task<Completion()>;
    std::mutex mutex;
    std::condition_variable_any available;
    std::queue<Job> jobs;
    std::condition_variable &completed;
    std::vector<std::jthread> threads;
    void work(std::stop_token stop) {
        while (true) {
            std::unique_lock lock(mutex);
            if (!available.wait(lock, stop, [this] { return !jobs.empty(); }))
                return;
            auto job = std::move(jobs.front());
            jobs.pop();
            lock.unlock();
            job();
            completed.notify_all();
        }
    }

  public:
    Executor(const J &cfg, std::condition_variable &cv) : completed(cv) {
        for (auto &model : cfg.at("models")) {
            for (int i = 0; i < model.at("slots").get<int>(); ++i)
                threads.emplace_back([this](std::stop_token stop) { work(stop); });
        }
    }
    std::future<Completion> submit(Inference inference, std::stop_token stop) {
        Job job([q = std::move(inference), stop] { return provider(q.model).submit(q, stop); });
        auto result = job.get_future();
        {
            std::lock_guard lock(mutex);
            if (jobs.size() >= threads.size())
                throw std::logic_error("slot invariant");
            jobs.push(std::move(job));
        }
        available.notify_one();
        return result;
    }
};
} // namespace rt
