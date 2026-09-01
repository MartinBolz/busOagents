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

// Fake model whose outcome is keyed off the PROMPT rather than fixed at
// construction — Scenario J needs one client that scripts a
// Completed/Failed/Stopped sequence across three tasks. A prompt containing
// "fail" returns Result{false, "", "boom"}; every other prompt returns
// Result{true, "answer: " + prompt, ""} (same echo convention as
// FakeLLMClient, so a test can tell which call's result landed).
class ScriptedLLMClient : public LLMClient {
public:
    explicit ScriptedLLMClient(std::chrono::milliseconds delay)
        : LLMClient(LLMConfig{"http://fake", "", "fake-model", 1000}),
          delay_(delay) {}

    Result complete(const std::string& prompt) const override {
        entered = true;
        ++calls;
        std::this_thread::sleep_for(delay_);
        if (prompt.find("fail") != std::string::npos) {
            return Result{false, "", "boom"};
        }
        return Result{true, "answer: " + prompt, ""};
    }

    mutable std::atomic<bool> entered{false};
    mutable std::atomic<int> calls{0};

private:
    std::chrono::milliseconds delay_;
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

// Mirrors src/main.cpp's ShutdownGuard. Declared LAST in a scenario (after
// every node/observer local), it is destroyed FIRST on any exit from that
// scenario's scope — including a future early return or an exception, not
// just today's normal fall-through — guaranteeing pool.shutdown() then
// bus.stop() run before the scenario's nodes are destroyed. Both calls are
// idempotent, so a scenario that also calls pool.shutdown()/bus.stop()
// explicitly mid-test (e.g. Scenario H) is unaffected by the extra call
// this adds at scope exit.
//
// NOT used by Scenario I: that scenario runs pool.shutdown() on its own
// dedicated thread and joins it before the scope ends, and ThreadPool's
// contract forbids calling shutdown() concurrently from two threads. Adding
// this guard there would risk exactly that (guard destructor racing the
// scenario's own shutdown thread) if a future early exit ever skipped the
// join — a hazard none of the other scenarios have, since none of them
// hand shutdown() to a second thread. Scenario I keeps the plain explicit
// bus.stop() (and relies on its own join, not a guard, for the pool) as a
// deliberate exception.
struct ShutdownGuard {
    ThreadPool& pool;
    CANBus& bus;
    ~ShutdownGuard() {
        pool.shutdown();
        bus.stop();
    }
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
        ShutdownGuard guard{pool, bus};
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
        ShutdownGuard guard{pool, bus};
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
        ShutdownGuard guard{pool, bus};
        bus.start();

        int doomed = human.new_task(1, "doomed");
        CHECK(wait_until([&] { return slow->entered.load(); }, ms(2000)));
        human.emergencyStop();

        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(2000)));
        std::this_thread::sleep_for(
            ms(600));  // give a second (stale) result time to (not) appear
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(1000)));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                CHECK(seen[0].target_id == 2);
                CHECK(seen[0].task_id == doomed);
                CHECK(seen[0].prompt.rfind("[error]", 0) == 0);
            }
        }
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 1);
            if (!history.empty()) {
                CHECK(history[0].taskID == doomed);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Stopped);
            }
        }
    }

    // --- C2: emergency stop also cancels QUEUED tasks (not just the active
    // one), and each cancellation is addressed to its OWN submitter — a
    // THREE-node shape (worker, submitter A, submitter B), since a single
    // submitter couldn't tell "A's stopped task" and "B's cancelled task"
    // apart by target_id alone. handle_emergency_stop()'s queue-drain was
    // never actually exercised by a test until now (a gap in the original
    // plan, not something changed here) — this is that missing coverage. ---
    {
        CANBus bus("AsyncBusC2");
        ThreadPool pool(2);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(300));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode submitterA(2, "SubmitterA");
        AgentNode submitterB(3, "SubmitterB");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&submitterA);
        bus.connect_node(&submitterB);
        bus.connect_node(&observer);
        ShutdownGuard guard{pool, bus};
        bus.start();

        int t1 = submitterA.new_task(1, "first");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));

        int t2 = submitterB.new_task(1, "second");  // queues behind t1

        // Same arbitration-race reasoning as Scenario E's comment: let t2's
        // NewTask frame land and get queued before the emergency stop
        // (higher priority in arbitration) is sent, so it can't arbitrate
        // ahead of t2 and leave the queue empty when the stop lands.
        std::this_thread::sleep_for(ms(50));

        submitterA.emergencyStop();  // either node may broadcast it

        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(2000)));
        CHECK(wait_until([&] { return observer.count() == 2; }, ms(2000)));
        std::this_thread::sleep_for(
            ms(500));  // give t1's stale in-flight completion time to (not) land
        CHECK(observer.count() == 2);
        CHECK(slow->calls.load() == 1);  // t2 was never dispatched to the model

        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 2);
            bool sawT1 = false;
            bool sawT2 = false;
            for (const CANFrame& frame : seen) {
                if (frame.target_id == 2) {
                    sawT1 = true;
                    CHECK(frame.task_id == t1);
                    CHECK(frame.prompt == "[error] task stopped before completion");
                } else if (frame.target_id == 3) {
                    sawT2 = true;
                    CHECK(frame.task_id == t2);
                    CHECK(frame.prompt == "[error] task cancelled by emergency stop");
                }
            }
            CHECK(sawT1);
            CHECK(sawT2);
        }
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 2);
            if (history.size() == 2) {
                CHECK(history[0].taskID == t1);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Stopped);
                CHECK(history[1].taskID == t2);
                CHECK(history[1].outcome == AgentNode::TaskOutcome::Cancelled);
            }
        }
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
        ShutdownGuard guard{pool, bus};
        bus.start();

        human.new_task(1, "doomed");
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(3000)));
        CHECK(observer.snapshot()[0].prompt.rfind("[error]", 0) == 0);
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));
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
        ShutdownGuard guard{pool, bus};
        bus.start();

        int task1 = human.new_task(1, "first");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));
        int task2 = human.new_task(1, "second");  // queues behind task1

        // StopTask (0x010) outranks NewTask (0x100) in arbitration, so
        // back-to-back sends could otherwise let the stop_task below race
        // ahead of the second new_task and arbitrate first — which would
        // leave "task2 was actually queued behind task1" untested on that
        // ordering. This settle lets the second new_task's frame land and
        // get arbitrated (queuing behind task1, since the worker is still
        // Working) before stop_task is even sent.
        std::this_thread::sleep_for(ms(50));

        human.stop_task(1, task1);

        // stop_task resets the agent (bumping the generation) and
        // immediately auto-starts task2 via runNextTask(). task1 now
        // reports an [error] "stopped" result of its own (Task 1) instead
        // of vanishing silently, so TWO results land: task1's stop result
        // and task2's eventual success.
        CHECK(wait_until([&] { return slow->calls.load() == 2; }, ms(2000)));
        CHECK(wait_until([&] { return observer.count() == 2; }, ms(3000)));
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(2000)));  // task2 must finish before the late-arrival settle below
        std::this_thread::sleep_for(
            ms(500));  // give a stray THIRD result time to (not) appear
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 2);
            bool sawTask1 = false;
            bool sawTask2 = false;
            for (const CANFrame& frame : seen) {
                if (frame.task_id == task1) {
                    sawTask1 = true;
                    CHECK(frame.prompt.rfind("[error]", 0) == 0);
                } else if (frame.task_id == task2) {
                    sawTask2 = true;
                    CHECK(frame.prompt == "answer: second");
                }
            }
            CHECK(sawTask1);
            CHECK(sawTask2);
        }
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 2);
            if (history.size() == 2) {
                CHECK(history[0].taskID == task1);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Stopped);
                CHECK(history[1].taskID == task2);
                CHECK(history[1].outcome == AgentNode::TaskOutcome::Completed);
            }
        }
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
        ShutdownGuard guard{pool, bus};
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
        {
            // The ledger half of the replace-then-succeed path: ReplaceTask
            // refines under the SAME task ID rather than creating a new
            // one, so exactly ONE history entry — Completed — is recorded
            // for task1, not two and not Failed for the discarded first
            // call (Scenario I is the sibling case: replace-then-refused).
            auto history = worker.finished_history();
            CHECK(history.size() == 1);
            if (!history.empty()) {
                CHECK(history[0].taskID == task1);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Completed);
            }
        }
    }

    // --- G: ReplaceTask with the WRONG task ID is ignored — a refinement
    // addressed to a task the receiver isn't currently working must not
    // touch whatever task it actually has active. This is the regression
    // guard for C1: before that fix, replace_task() stamped the frame with
    // the SENDER's own current task ID instead of the target task's, so a
    // stale/unrelated ID could silently hijack an in-flight task ---
    {
        CANBus bus("AsyncBusG");
        ThreadPool pool(2);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(300));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        ShutdownGuard guard{pool, bus};
        bus.start();

        int task1 = human.new_task(1, "original prompt");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));

        human.replace_task(1, task1 + 999, "hijack");  // wrong task id

        std::this_thread::sleep_for(
            ms(200));  // give a wrongful re-dispatch time to (not) happen
        CHECK(slow->calls.load() == 1);  // no second dispatch was triggered
        {
            auto prompts = slow->prompts();
            CHECK(prompts.size() == 1);
            if (!prompts.empty()) {
                // "hijack" must never reach the model.
                CHECK(prompts[0] == "original prompt");
            }
        }

        // The original task must still complete normally afterward.
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(3000)));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                CHECK(seen[0].task_id == task1);
                CHECK(seen[0].prompt == "answer: original prompt");
            }
        }
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));
    }

    // --- H: dispatch after pool shutdown must not wedge the agent in
    // Working forever — the enqueue refusal is reported as an [error]
    // AgentResult and the agent returns to Idle ---
    {
        CANBus bus("AsyncBusH");
        ThreadPool pool(2);
        auto fake = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "should never run", ""}, ms(10));
        AgentNode worker(1, "Worker", fake, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        ShutdownGuard guard{pool, bus};
        bus.start();

        pool.shutdown();  // pool is down; bus keeps running

        int task = human.new_task(1, "doomed by shutdown");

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
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 1);
            if (!history.empty()) {
                CHECK(history[0].taskID == task);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Failed);
            }
        }
    }

    // --- I: ReplaceTask arriving after pool shutdown has begun — asserts
    // the composed invariant of C2's generation bump and W4's refused
    // dispatch together: exactly ONE result, never two (the stale original
    // call must still be discarded), never zero (the agent must not be
    // stranded in Working) ---
    {
        CANBus bus("AsyncBusI");
        ThreadPool pool(1);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(1500));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        // No ShutdownGuard here — see the comment on ShutdownGuard's
        // definition for why: this scenario owns shutdown() on its own
        // thread and joins it explicitly below.
        bus.start();

        int task1 = human.new_task(1, "original prompt");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));

        // shutdown() blocks until the in-flight 1500ms call returns, so it
        // must run on its own thread while the ReplaceTask below is sent
        // from this one — otherwise there is no way to land a ReplaceTask
        // while shutdown is "in progress but not yet joined."
        std::thread shutter([&] { pool.shutdown(); });
        std::this_thread::sleep_for(ms(100));

        human.replace_task(1, task1, "refined prompt");

        // The re-dispatch attempt is refused (pool already stopping).
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(3000)));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                CHECK(seen[0].task_id == task1);
                CHECK(seen[0].prompt.rfind("[error]", 0) == 0);
            }
        }
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));

        shutter.join();
        std::this_thread::sleep_for(
            ms(500));  // give the stale original call's result time to (not) land
        CHECK(observer.count() == 1);
        {
            // The sharp case: a generation bump (ReplaceTask) composed with
            // a refused re-dispatch (shutdown) — exactly ONE record, never
            // two, is the assertion a double-record bug would actually
            // surface on.
            auto history = worker.finished_history();
            CHECK(history.size() == 1);
            if (!history.empty()) {
                CHECK(history[0].taskID == task1);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Failed);
            }
        }

        bus.stop();
    }

    // --- J: lifecycle history — a Completed task, a Failed task, and a
    // Stopped task, all on one worker, each recording its terminal outcome
    // in finish order while also emitting exactly one AgentResult apiece.
    // This is the cross-check for Task 1: finished_history() must agree
    // with what actually got reported to the requester. ---
    {
        CANBus bus("AsyncBusJ");
        ThreadPool pool(2);
        auto scripted = std::make_shared<ScriptedLLMClient>(ms(300));
        AgentNode worker(1, "Worker", scripted, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        ShutdownGuard guard{pool, bus};
        bus.start();

        // t1: succeeds. Dispatched and awaited to completion before t2 so
        // the finish order below is deterministic.
        int t1 = human.new_task(1, "succeed please");
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(3000)));
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));

        // t2: fails ("fail" in the prompt trips the canned failure).
        int t2 = human.new_task(1, "please fail this one");
        CHECK(wait_until([&] { return observer.count() == 2; }, ms(3000)));
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));

        // t3: stopped mid-flight via a plain (non-emergency) stop_task.
        int t3 = human.new_task(1, "slow one, uninterrupted by this prompt");
        CHECK(wait_until([&] { return scripted->calls.load() == 3; }, ms(2000)));
        human.stop_task(1, t3);

        CHECK(wait_until([&] { return observer.count() == 3; }, ms(3000)));
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));
        std::this_thread::sleep_for(
            ms(500));  // give t3's stale in-flight completion time to (not) land
        CHECK(observer.count() == 3);

        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 3);
            bool sawT1 = false, sawT2 = false, sawT3 = false;
            for (const CANFrame& frame : seen) {
                if (frame.task_id == t1) {
                    sawT1 = true;
                    CHECK(frame.prompt == "answer: succeed please");
                } else if (frame.task_id == t2) {
                    sawT2 = true;
                    CHECK(frame.prompt == "[error] boom");
                } else if (frame.task_id == t3) {
                    sawT3 = true;
                    CHECK(frame.prompt.rfind("[error]", 0) == 0);
                }
            }
            CHECK(sawT1);
            CHECK(sawT2);
            CHECK(sawT3);
        }
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 3);
            if (history.size() == 3) {
                CHECK(history[0].taskID == t1);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Completed);
                CHECK(history[1].taskID == t2);
                CHECK(history[1].outcome == AgentNode::TaskOutcome::Failed);
                CHECK(history[2].taskID == t3);
                CHECK(history[2].outcome == AgentNode::TaskOutcome::Stopped);
            }
        }
    }

    // --- K: stop_task cancels a QUEUED task without ever dispatching it to
    // the model, while the currently active task keeps running undisturbed.
    // A wrong task ID that matches neither the active task nor anything in
    // the queue is a silent no-op — no result, no history entry. ---
    {
        CANBus bus("AsyncBusK");
        ThreadPool pool(2);
        // ms(1500), not ms(300): the negative-case wait (150ms) plus the
        // arbitration-race settle (50ms) leave only ~90ms of slack inside a
        // 300ms window before t1 could complete out from under the later
        // Working-state assertions — same generous-delay precedent as
        // Scenario I.
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(1500));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);
        ShutdownGuard guard{pool, bus};
        bus.start();

        int t1 = human.new_task(1, "first");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));

        // Negative: an unknown task ID matches neither the active task nor
        // the (currently empty) queue — silent no-op, t1 keeps running.
        human.stop_task(1, 9999);
        std::this_thread::sleep_for(
            ms(150));  // give a stray result/history entry time to (not) appear
        CHECK(observer.count() == 0);
        CHECK(worker.finished_history().empty());
        CHECK(worker.state() == AgentNode::NodeState::Working);
        CHECK(slow->calls.load() == 1);

        int t2 = human.new_task(1, "second");  // queues behind t1 (worker is Working)

        // Same arbitration-race reasoning as Scenario E's comment: let t2's
        // NewTask frame land and get queued before stop_task (higher
        // priority in arbitration) is sent, so it can't arbitrate first.
        std::this_thread::sleep_for(ms(50));

        human.stop_task(1, t2);

        // The cancel is synchronous on the bus thread once the StopTask
        // frame is processed — it does not wait for t1 to finish.
        CHECK(wait_until([&] { return observer.count() == 1; }, ms(2000)));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                CHECK(seen[0].target_id == 2);
                CHECK(seen[0].sender == 1);
                CHECK(seen[0].task_id == t2);
                CHECK(seen[0].prompt == "[error] task cancelled while queued");
            }
        }
        // t1 is still running; t2 was never dispatched to the model.
        CHECK(worker.state() == AgentNode::NodeState::Working);
        CHECK(slow->calls.load() == 1);

        // t1 now finishes normally.
        CHECK(wait_until([&] { return observer.count() == 2; }, ms(3000)));
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));
        std::this_thread::sleep_for(
            ms(500));  // give a stray THIRD result time to (not) appear
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 2);
            bool sawT1 = false;
            bool sawT2 = false;
            for (const CANFrame& frame : seen) {
                if (frame.task_id == t1) {
                    sawT1 = true;
                    CHECK(frame.prompt == "answer: first");
                } else if (frame.task_id == t2) {
                    sawT2 = true;
                    CHECK(frame.prompt == "[error] task cancelled while queued");
                }
            }
            CHECK(sawT1);
            CHECK(sawT2);
        }
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 2);
            if (history.size() == 2) {
                CHECK(history[0].taskID == t2);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Cancelled);
                CHECK(history[1].taskID == t1);
                CHECK(history[1].outcome == AgentNode::TaskOutcome::Completed);
            }
        }
    }

    // --- K2: the cancel notification for a queued task must go to that
    // task's ORIGINAL submitter, not to whoever issued the StopTask — a
    // THREE-node shape, since Scenario K's stop_task and new_task share a
    // single sender and so cannot tell `it->sender` (correct) apart from
    // `frame.sender` (the StopTask's own issuer) in the target_id
    // assertion. Submitter (id 2) assigns t1 and t2; a DIFFERENT node,
    // Canceller (id 3), issues stop_task(1, t2). If the implementation used
    // frame.sender instead of it->sender, this result would be addressed to
    // id 3 and the target_id assertion below would fail. ---
    {
        CANBus bus("AsyncBusK2");
        ThreadPool pool(2);
        auto slow = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "", ""}, ms(300));  // content unused; see FakeLLMClient
        AgentNode worker(1, "Worker", slow, &pool);
        AgentNode submitter(2, "Submitter");
        AgentNode canceller(3, "Canceller");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&submitter);
        bus.connect_node(&canceller);
        bus.connect_node(&observer);
        ShutdownGuard guard{pool, bus};
        bus.start();

        int t1 = submitter.new_task(1, "first");
        CHECK(wait_until([&] { return slow->calls.load() == 1; }, ms(2000)));

        int t2 = submitter.new_task(1, "second");  // queues behind t1

        // Same arbitration-race reasoning as Scenario E's comment: let t2's
        // NewTask frame land and get queued before stop_task (higher
        // priority in arbitration) is sent, so it can't arbitrate first.
        std::this_thread::sleep_for(ms(50));

        canceller.stop_task(1, t2);  // issued by a node OTHER than the submitter

        CHECK(wait_until([&] { return observer.count() == 1; }, ms(2000)));
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 1);
            if (!seen.empty()) {
                // Must be addressed to the ORIGINAL submitter (id 2), never
                // to the canceller (id 3) who merely issued the StopTask.
                CHECK(seen[0].target_id == 2);
                CHECK(seen[0].sender == 1);
                CHECK(seen[0].task_id == t2);
                CHECK(seen[0].prompt == "[error] task cancelled while queued");
            }
        }
        // t1 is still running; t2 was never dispatched to the model.
        CHECK(worker.state() == AgentNode::NodeState::Working);
        CHECK(slow->calls.load() == 1);

        // t1 now finishes normally.
        CHECK(wait_until([&] { return observer.count() == 2; }, ms(3000)));
        CHECK(wait_until(
            [&] { return worker.state() == AgentNode::NodeState::Idle; },
            ms(1000)));
        std::this_thread::sleep_for(
            ms(500));  // give a stray THIRD result time to (not) appear
        {
            auto seen = observer.snapshot();
            CHECK(seen.size() == 2);
            bool sawT1 = false;
            bool sawT2 = false;
            for (const CANFrame& frame : seen) {
                if (frame.task_id == t1) {
                    sawT1 = true;
                    CHECK(frame.target_id == 2);
                    CHECK(frame.prompt == "answer: first");
                } else if (frame.task_id == t2) {
                    sawT2 = true;
                    CHECK(frame.target_id == 2);
                    CHECK(frame.prompt == "[error] task cancelled while queued");
                }
            }
            CHECK(sawT1);
            CHECK(sawT2);
        }
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 2);
            if (history.size() == 2) {
                CHECK(history[0].taskID == t2);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Cancelled);
                CHECK(history[1].taskID == t1);
                CHECK(history[1].outcome == AgentNode::TaskOutcome::Completed);
            }
        }
    }

    if (failures == 0) std::printf("async_agent_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
