#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../include/AgentNode.h"
#include "../include/CANBus.h"
#include "../include/LLMClient.h"
#include "../include/ThreadPool.h"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

// Fake model with a configurable service time. `entered` lets tests wait
// until the call is genuinely in flight on a worker thread. `calls` counts
// invocations, for tests that dispatch the same client across more than one
// task and need to tell those separate calls apart. `prompts` records every
// prompt passed to complete(), in call order — it runs on worker threads,
// so access is guarded by a mutex.
//
// On success (`canned.ok == true`) complete() ALWAYS returns
// "answer: " + prompt — the constructor's `canned.content` is not used for
// a successful result. This makes the delivered content itself prove which
// call's result landed, which matters for a test (Scenario F) that must
// tell a stale in-flight call's result apart from a fresh one's: a fixed
// canned string would pass even if the wrong call's result were the one
// delivered. On failure (`canned.ok == false`) complete() returns `canned`
// unchanged — AgentNode reports `canned.error`, not `canned.content`, on
// failure, so there is nothing to make prompt-dependent there.
class FakeLLMClient : public LLMClient {
public:
    FakeLLMClient(Result canned, std::chrono::milliseconds delay)
        : LLMClient(LLMConfig{"http://fake", "", "fake-model", 1000}),
          canned_(std::move(canned)), delay_(delay) {}

    Result complete(const std::string& prompt) const override {
        entered = true;
        ++calls;
        {
            std::lock_guard<std::mutex> lock(promptsMutex_);
            prompts_.push_back(prompt);
        }
        std::this_thread::sleep_for(delay_);
        if (!canned_.ok) {
            return canned_;
        }
        return Result{true, "answer: " + prompt, ""};
    }

    std::vector<std::string> prompts() const {
        std::lock_guard<std::mutex> lock(promptsMutex_);
        return prompts_;
    }

    mutable std::atomic<bool> entered{false};
    mutable std::atomic<int> calls{0};

private:
    Result canned_;
    std::chrono::milliseconds delay_;
    mutable std::mutex promptsMutex_;
    mutable std::vector<std::string> prompts_;
};

// Thread-safe AgentResult recorder (receive_frame runs on the bus thread).
class ResultObserver : public CANNode {
public:
    ResultObserver() : CANNode(999, "Observer") {}

    void receive_frame(const CANFrame& frame) override {
        if (frame.identifier != CANFrame::MsgType::AgentResult) return;
        std::lock_guard<std::mutex> lock(m);
        results.push_back(frame);
    }

    std::size_t count() {
        std::lock_guard<std::mutex> lock(m);
        return results.size();
    }

    std::vector<CANFrame> snapshot() {
        std::lock_guard<std::mutex> lock(m);
        return results;
    }

private:
    std::mutex m;
    std::vector<CANFrame> results;
};

} // namespace

int main() {
    using ms = std::chrono::milliseconds;

    // --- A: async round trip with zero ticks; queue drains across completions ---
    {
        CANBus bus("AsyncBusA");
        ThreadPool pool(2);
        auto fake = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(30));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", fake, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        bus.start();

        int task1 = human.new_task(1, "first");
        int task2 = human.new_task(1, "second");

        CHECK(wait_until([&] { return observer.count() == 2; }, ms(5000)));
        bool sawTask1 = false;
        bool sawTask2 = false;
        for (const CANFrame& frame : observer.snapshot()) {
            CHECK(frame.target_id == 2);
            CHECK(frame.sender == 1);
            if (frame.task_id == task1) {
                sawTask1 = true;
                CHECK(frame.prompt == "answer: first");
            } else if (frame.task_id == task2) {
                sawTask2 = true;
                CHECK(frame.prompt == "answer: second");
            }
        }
        CHECK(sawTask1);
        CHECK(sawTask2);
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));

        pool.shutdown();
        bus.stop();
    }

    // --- B: a slow agent does not stall the bus for other agents ---
    {
        CANBus bus("AsyncBusB");
        ThreadPool pool(2);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(600));  // content unused; see FakeLLMClient
        auto fast = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(0));  // content unused; see FakeLLMClient
        AgentNode slowWorker(1, "SlowWorker", slow, &pool);
        AgentNode fastWorker(2, "FastWorker", fast, &pool);
        AgentNode human(3, "Human");
        ResultObserver observer;
        bus.connect_node(&slowWorker);
        bus.connect_node(&fastWorker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        bus.start();

        human.new_task(1, "slow prompt");
        CHECK(wait_until([&] { return slow->entered.load(); }, ms(2000)));
        human.new_task(2, "fast prompt");

        // The fast result must arrive while the slow call is still running.
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(400)));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1 && seen[0].sender == 2);
        }
        CHECK(wait_until([&] { return observer.count() == 2; }, ms(3000)));

        pool.shutdown();
        bus.stop();
    }

    // --- C: emergency stop mid-call discards the in-flight result ---
    {
        CANBus bus("AsyncBusC");
        ThreadPool pool(2);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(300));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        bus.start();

        human.new_task(1, "doomed");
        CHECK(wait_until([&] { return slow->entered.load(); }, ms(2000)));
        human.emergencyStop();

        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(2000)));
        std::this_thread::sleep_for(ms(600));  // give a wrong result time to (not) appear
        CHECK(observer.count() == 0);

        pool.shutdown();
        bus.stop();
    }

    // --- D: async failure emits [error] and the agent recovers ---
    {
        CANBus bus("AsyncBusD");
        ThreadPool pool(1);
        auto failing = std::make_shared<FakeLLMClient>(
            LLMClient::Result{false, "", "connection refused"}, ms(10));
        AgentNode worker(1, "Worker", failing, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        bus.start();

        human.new_task(1, "doomed");
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(3000)));
        CHECK(observer.snapshot()[0].prompt.rfind("[error]", 0) == 0);
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));

        pool.shutdown();
        bus.stop();
    }

    // --- E: non-emergency stop_task during async Working discards the
    // stale completion and auto-starts the queued task ---
    {
        CANBus bus("AsyncBusE");
        ThreadPool pool(2);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(300));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        bus.start();

        int task1 = human.new_task(1, "first");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));
        int task2 = human.new_task(1, "second");  // queues behind task1

        human.stop_task(1, task1);

        // stop_task resets the agent (bumping the generation) and
        // immediately auto-starts task2 via runNextTask().
        CHECK(wait_until([&] { return slow->calls.load() == 2; }, ms(2000)));
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(3000)));
        std::this_thread::sleep_for(
            ms(500));  // give task1's late completion time to (not) land
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                CHECK(seen[0].task_id == task2);
                CHECK(seen[0].task_id != task1);
            }
        }
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));

        pool.shutdown();
        bus.stop();
    }

    // --- F: ReplaceTask mid-flight bumps the generation and re-dispatches
    // with the refined prompt under the SAME task ID, instead of letting
    // the stale in-flight result land as the task's final answer ---
    {
        CANBus bus("AsyncBusF");
        ThreadPool pool(2);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(300));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        bus.start();

        int task1 = human.new_task(1, "original prompt");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));

        human.replace_task(1, task1, "refined prompt");

        // The refine must trigger a second dispatch (the stale first call
        // is left to finish and be discarded).
        CHECK(wait_until([&] { return slow->calls.load() == 2; }, ms(2000)));

        // Exactly ONE AgentResult must land for task1 — settle well past
        // both calls' service time and make sure a stray second result
        // (from the discarded first call) never shows up.
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(3000)));
        std::this_thread::sleep_for(ms(500));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                CHECK(seen[0].task_id == task1);
                // The fake echoes its prompt into the answer, so this
                // proves the SECOND (refined-prompt) call's result is what
                // landed, not the stale first call's — a content-blind
                // assertion (e.g. a fixed canned string) would pass even
                // if the wrong call's result were delivered, which is
                // exactly the bug this scenario guards against.
                CHECK(seen[0].prompt == "answer: refined prompt");
            }
        }
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));
        {
            auto prompts = slow->prompts();
            CHECK(prompts.size() == 2);
            if (prompts.size() == 2) {
                CHECK(prompts[0] == "original prompt");
                CHECK(prompts[1] == "refined prompt");
            }
        }

        pool.shutdown();
        bus.stop();
    }

    // --- G: dispatch after pool shutdown must not wedge the agent in
    // Working forever — the enqueue refusal is reported as an [error]
    // AgentResult and the agent returns to Idle ---
    {
        CANBus bus("AsyncBusG");
        ThreadPool pool(2);
        auto fake = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "should never run", ""}, ms(10));
        AgentNode worker(1, "Worker", fake, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        bus.start();

        pool.shutdown();  // pool is down; bus keeps running

        human.new_task(1, "doomed by shutdown");

        CHECK(wait_until([&] { return observer.count() == 1; }, ms(2000)));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                CHECK(seen[0].target_id == 2);
                CHECK(seen[0].prompt.rfind("[error]", 0) == 0);
            }
        }
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));
        CHECK(fake->calls.load() == 0);  // the model was never actually called

        bus.stop();
    }

    if (failures == 0) std::printf("async_agent_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
