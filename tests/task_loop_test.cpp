#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "../include/AgentNode.h"
#include "../include/CANBus.h"
#include "../include/LLMClient.h"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

namespace {

// Test seam from Task 2: complete() is virtual, so this fake replaces the
// network entirely. `prompts` is mutable because complete() is const.
class FakeLLMClient : public LLMClient {
public:
    explicit FakeLLMClient(Result canned)
        : LLMClient(LLMConfig{"http://fake", "", "fake-model", 1000}),
          canned_(std::move(canned)) {}

    Result complete(const std::string& prompt) const override {
        prompts.push_back(prompt);
        return canned_;
    }

    mutable std::vector<std::string> prompts;

private:
    Result canned_;
};

// Records every AgentResult frame on the bus, regardless of target.
class ResultObserver : public CANNode {
public:
    ResultObserver() : CANNode(999, "Observer") {}

    void receive_frame(const CANFrame& frame) override {
        if (frame.identifier == CANFrame::MsgType::AgentResult) {
            results.push_back(frame);
        }
    }

    std::vector<CANFrame> results;
};

void drain(CANBus& bus, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        bus.tick();
    }
}

} // namespace

int main() {
    // --- Success path: two tasks complete and the queue drains ---
    {
        CANBus bus("TestBus");
        auto fake = std::make_shared<FakeLLMClient>(
            LLMClient::Result{true, "canned response", ""});
        AgentNode worker(1, "Worker", fake);
        AgentNode human(2, "Human");  // no client: requester only
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);

        int task1 = human.new_task(1, "first prompt");
        int task2 = human.new_task(1, "second prompt");
        drain(bus, 12);

        CHECK(observer.results.size() == 2);
        // NOTE: same-priority frames pop in unspecified order (known
        // tie-break gap, tracked separately), so assert order-agnostically.
        bool saw_task1 = false;
        bool saw_task2 = false;
        for (const CANFrame& frame : observer.results) {
            CHECK(frame.target_id == 2);           // back to the requester
            CHECK(frame.sender == 1);              // from the worker
            CHECK(frame.prompt == "canned response");
            if (frame.task_id == task1) saw_task1 = true;
            if (frame.task_id == task2) saw_task2 = true;
        }
        CHECK(saw_task1);
        CHECK(saw_task2);
        CHECK(fake->prompts.size() == 2);
        CHECK(worker.state() == AgentNode::NodeState::Idle);
        CHECK(bus.state() == BusState::Idle);

        // History records both finished tasks. Which of task1/task2 the bus
        // arbitrates first is unspecified (see the same-priority NOTE
        // above), so — like the AgentResult check above — this is
        // order-agnostic rather than asserting a fixed index.
        {
            auto history = worker.finished_history();
            CHECK(history.size() == 2);
            bool sawTask1 = false;
            bool sawTask2 = false;
            for (const auto& entry : history) {
                CHECK(entry.outcome == AgentNode::TaskOutcome::Completed);
                if (entry.taskID == task1) sawTask1 = true;
                if (entry.taskID == task2) sawTask2 = true;
            }
            CHECK(sawTask1);
            CHECK(sawTask2);
        }
    }

    // --- Failure path: error reported, agent recovers to Idle ---
    {
        CANBus bus("TestBus2");
        auto fake = std::make_shared<FakeLLMClient>(
            LLMClient::Result{false, "", "connection refused"});
        AgentNode worker(1, "Worker", fake);
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);

        int task = human.new_task(1, "doomed prompt");
        drain(bus, 8);

        CHECK(observer.results.size() == 1);
        CHECK(observer.results[0].prompt.rfind("[error]", 0) == 0);
        CHECK(worker.state() == AgentNode::NodeState::Idle);

        {
            auto history = worker.finished_history();
            CHECK(history.size() == 1);
            if (!history.empty()) {
                CHECK(history[0].taskID == task);
                CHECK(history[0].outcome == AgentNode::TaskOutcome::Failed);
            }
        }
    }

    // --- No client: behavior unchanged (stays Working, no result) ---
    {
        CANBus bus("TestBus3");
        AgentNode worker(1, "Worker");  // two-arg constructor still works
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);

        human.new_task(1, "offline prompt");
        drain(bus, 8);

        CHECK(observer.results.empty());
        CHECK(worker.state() == AgentNode::NodeState::Working);
        // recordOutcome() itself is not gated on llm — only emission is
        // (an offline agent hit by stop_task/emergencyStop would still
        // record an outcome). This scenario records nothing because no
        // task ever reaches a terminal state at all: with no llm, the
        // agent never executes or emits, and nothing here stops or cancels
        // it either — it's simply left parked in Working.
        CHECK(worker.finished_history().empty());
    }

    // --- Offline emergency stop: an offline agent can still be Working
    // (parked, since it never executes) and can still have a queued task.
    // emergencyStop() records BOTH outcomes even though it emits NO
    // AgentResult for either (emission is llm-gated, recording is not —
    // see the comment on the previous scenario's assertion above). ---
    {
        CANBus bus("TestBus4");
        AgentNode worker(1, "Worker");  // offline: no llm
        AgentNode human(2, "Human");
        ResultObserver observer;
        bus.connect_node(&worker);
        bus.connect_node(&human);
        bus.connect_node(&observer);

        int t1 = human.new_task(1, "active task");
        drain(bus, 2);  // deliver + process: worker starts t1, parked Working
        CHECK(worker.state() == AgentNode::NodeState::Working);

        int t2 = human.new_task(1, "queued task");
        drain(bus, 2);  // deliver + process: worker still Working, so t2 queues

        human.emergencyStop();
        drain(bus, 2);  // deliver + process the EmergencyStop frame

        CHECK(worker.state() == AgentNode::NodeState::Idle);
        CHECK(observer.results.empty());  // emission is llm-gated; offline emits nothing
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

    if (failures == 0) {
        std::printf("task_loop_test: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
