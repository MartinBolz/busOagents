#include <iostream>
#include <chrono>
#include <string>
#include <cstdlib>
#include <memory>
#include <atomic>
#include <csignal>
#include <thread>

#include "../include/CANBus.h"
#include "../include/AgentNode.h"
#include "../include/LoggerNode.h"
#include "../include/LLMConfig.h"
#include "../include/LLMClient.h"
#include "../include/ThreadPool.h"

void run_bus_cycle(CANBus& bus) {
    // Tick 1: arbitrate and broadcast one frame.
    bus.tick();

    // Tick 2: nodes process that frame.
    bus.tick();
}

void print_test(const std::string& testName) {
    std::cout << "\n========================================\n";
    std::cout << testName << '\n';
    std::cout << "========================================\n";
}

namespace {
std::atomic<bool> g_interrupted{false};
}

extern "C" void handle_sigint(int){
    g_interrupted.store(true);
}

// Sees every frame on the bus; counts AgentResult frames so the demo's
// wait loop cannot miss a fast Working->Idle transition on either task.
class DemoResultWatcher : public CANNode {
public:
    DemoResultWatcher() : CANNode(998, "ResultWatcher") {}

    void receive_frame(const CANFrame& frame) override {
        if (frame.identifier == CANFrame::MsgType::AgentResult) {
            resultCount.fetch_add(1);
        }
    }

    std::atomic<int> resultCount{0};
};

// Mirrors CANBus::printState()'s precedent: a switch with NO default case
// over every enumerator, plus a trailing fallback return. With no default,
// -Wswitch (enabled via -Wall) flags this function the moment a new
// TaskOutcome enumerator is added anywhere it isn't handled here, instead
// of a future outcome silently falling through to the wrong label.
static const char* outcome_name(AgentNode::TaskOutcome outcome) {
    switch (outcome) {
        case AgentNode::TaskOutcome::Completed:
            return "completed";
        case AgentNode::TaskOutcome::Failed:
            return "failed";
        case AgentNode::TaskOutcome::Stopped:
            return "stopped";
        case AgentNode::TaskOutcome::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

// Runs when LLM_BASE_URL/LLM_MODEL are configured: the always-on bus
// thread routes one real task end to end — no manual tick() anywhere.
// Ctrl-C stops the demo cleanly at any point.
int run_llm_demo(std::shared_ptr<const LLMClient> llm) {
    std::signal(SIGINT, handle_sigint);

    CANBus bus("LiveBus");
    ThreadPool pool(2);

    AgentNode worker(1, "Worker Agent", llm, &pool);
    AgentNode human(2, "Human User");
    LoggerNode logger(100, "Logger");
    DemoResultWatcher watcher;

    bus.connect_node(&worker);
    bus.connect_node(&human);
    bus.connect_node(&logger);
    bus.connect_node(&watcher);

    // Declared last so it is destroyed FIRST on unwind: guarantees
    // pool.shutdown() then bus.stop() run before worker/human/logger/
    // watcher are destroyed no matter how this function exits (today that's
    // always the fall-through below, but an exception or a future early
    // return would otherwise destroy the nodes while jobs captured on the
    // pool, or the bus thread, still reference them). Both calls are
    // idempotent, so the explicit calls at the end of the normal path are
    // harmless double-calls, not bugs.
    struct ShutdownGuard {
        ThreadPool& pool;
        CANBus& bus;
        ~ShutdownGuard() {
            pool.shutdown();
            bus.stop();
        }
    } shutdownGuard{pool, bus};

    print_test("LIVE LLM DEMO: ALWAYS-ON BUS, TWO TASKS (CTRL-C TO STOP)");

    bus.start();
    constexpr int kDemoTasks = 2;
    human.new_task(
        worker.getID(),
        "In one short sentence, say something interesting about beer."
    );
    human.new_task(
        worker.getID(),
        "In one short sentence, name a classic beer style."
    );

    // Wait for both tasks to complete (or Ctrl-C /
    // a 90s safety deadline, comfortably above any configured timeout).
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (!g_interrupted.load() && watcher.resultCount.load() < kDemoTasks &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // Let the result frames reach the requester before shutting down.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    std::cout << "shutting down (waiting for any in-flight model call)..."
              << std::endl;
    // pool.shutdown() below blocks until any in-flight call returns (up to
    // LLM_TIMEOUT_MS) — restore the default SIGINT handler now so a second
    // Ctrl-C during that wait actually aborts the process, instead of
    // being swallowed by handle_sigint() with no effect until the join
    // that's already in progress finishes on its own.
    std::signal(SIGINT, SIG_DFL);
    pool.shutdown();
    bus.stop();

    print_test("TASK LIFECYCLE SUMMARY");
    const std::vector<AgentNode::FinishedTask> history = worker.finished_history();
    // Prints the count against kDemoTasks even when they match, so a task
    // lost to one of README's documented shutdown cases shows up as a
    // visible gap (e.g. "1 of 2") instead of silently omitted rows.
    std::cout << history.size() << " of " << kDemoTasks
              << " tasks reached a terminal state" << std::endl;
    for (const AgentNode::FinishedTask& finished : history) {
        std::cout << "task " << finished.taskID << " -> "
                  << outcome_name(finished.outcome) << std::endl;
    }

    print_test("LIVE DEMO COMPLETE");
    return 0;
}

int main() {
    LLMConfigResult llmConfig = load_llm_config_from_env();
    if (!llmConfig.error.empty()) {
        std::cerr << "LLM configuration error: " << llmConfig.error << '\n'
                  << "Set LLM_BASE_URL and LLM_MODEL together, or unset both "
                  << "to run the offline demo.\n";
        return 1;
    }
    if (llmConfig.config) {
        auto llm = std::make_shared<const LLMClient>(*llmConfig.config);
        return run_llm_demo(llm);
    }

    CANBus bus("MainBus");

    AgentNode agent1(1, "Agent One");
    AgentNode agent2(2, "Agent Two");
    AgentNode human(3, "Human User");
    LoggerNode logger(100, "Logger");

    // Every node that transmits or receives must be connected.
    bus.connect_node(&agent1);
    bus.connect_node(&agent2);
    bus.connect_node(&human);
    bus.connect_node(&logger);

    print_test("DEFAULT NETWORK");
    bus.CANBusPrint();

    // ---------------------------------------------------------
    // TEST 1:
    // Human assigns a new task to Agent One.
    // ---------------------------------------------------------

    print_test("TEST 1: HUMAN SENDS NEW TASK TO AGENT ONE");

    int agent1TaskID = human.new_task(
        agent1.getID(),
        "Tell me something interesting about beer."
    );

    run_bus_cycle(bus);

    // Expected:
    // Agent One stores and begins the task.
    // Agent Two ignores the frame.
    // Human ignores the frame because it is the sender.
    // Logger records the frame.

    // ---------------------------------------------------------
    // TEST 2:
    // Agent One delegates work to Agent Two.
    // ---------------------------------------------------------

    print_test("TEST 2: AGENT ONE DELEGATES TO AGENT TWO");

    int agent2TaskID = agent1.new_task(
        agent2.getID(),
        "Explain how beer fermentation works."
    );

    run_bus_cycle(bus);

    // Expected:
    // Agent Two stores and begins the task.
    // Human ignores it.
    // Logger records it.

    // ---------------------------------------------------------
    // TEST 3:
    // Human changes Agent One's prompt without creating
    // a different task.
    // ---------------------------------------------------------

    print_test("TEST 3: HUMAN REPLACES AGENT ONE TASK PROMPT");

    human.replace_task(
        agent1.getID(),
        agent1TaskID,
        "Focus specifically on the history of beer brewing."
    );

    run_bus_cycle(bus);

    // Expected:
    // Agent One keeps the same task ID.
    // Agent One updates its current prompt.
    // Agent Two ignores the frame.
    // Logger records it.

    // ---------------------------------------------------------
    // TEST 4:
    // Agent One replaces Agent Two's prompt.
    // ---------------------------------------------------------

    print_test("TEST 4: AGENT ONE REPLACES AGENT TWO TASK PROMPT");

    agent1.replace_task(
        agent2.getID(),
        agent2TaskID,
        "Give a short explanation of yeast's role in fermentation."
    );

    run_bus_cycle(bus);

    // Expected:
    // Agent Two updates its current prompt.
    // Agent Two keeps agent2TaskID.
    // Logger records the frame.

    // ---------------------------------------------------------
    // TEST 5:
    // Human stops Agent Two's current task.
    // ---------------------------------------------------------

    print_test("TEST 5: HUMAN STOPS AGENT TWO TASK");

    human.stop_task(
        agent2.getID(),
        agent2TaskID
    );

    run_bus_cycle(bus);

    // Expected:
    // Agent Two enters Stopping or Idle depending on your logic.
    // Agent One ignores it.
    // Logger records it.

    // ---------------------------------------------------------
    // TEST 6:
    // Attempt to stop the wrong task ID.
    // ---------------------------------------------------------

    print_test("TEST 6: STOP REQUEST WITH WRONG TASK ID");

    human.stop_task(
        agent1.getID(),
        9999
    );

    run_bus_cycle(bus);

    // Expected:
    // Agent One rejects or ignores the request because task 9999
    // is not its current task.
    // Logger still records the attempted command.

    // ---------------------------------------------------------
    // TEST 7:
    // Human stops Agent One's correct task.
    // ---------------------------------------------------------

    print_test("TEST 7: HUMAN STOPS AGENT ONE CORRECTLY");

    human.stop_task(
        agent1.getID(),
        agent1TaskID
    );

    run_bus_cycle(bus);

    // Expected:
    // Agent One stops agent1TaskID.
    // Logger records the frame.

    // ---------------------------------------------------------
    // TEST 8:
    // Both agents receive new tasks before the bus ticks.
    // This demonstrates arbitration.
    // ---------------------------------------------------------

    print_test("TEST 8: MULTIPLE FRAMES WAITING FOR ARBITRATION");

    human.new_task(
        agent1.getID(),
        "Describe the ingredients used to make beer."
    );

    human.new_task(
        agent2.getID(),
        "Describe the difference between ale and lager."
    );

    // There are two queued transmissions, so each one needs
    // its own transmit/process cycle.
    run_bus_cycle(bus);
    run_bus_cycle(bus);

    // Expected:
    // Frames are broadcast according to MsgType priority.
    // Each agent stores only its own task.
    // Logger records both frames.

    
    // ---------------------------------------------------------
    // FINAL STATE
    // ---------------------------------------------------------

    print_test("FINAL BUS STATE");
    bus.CANBusPrint();

    print_test("FINAL AGENT INFORMATION");

    std::cout << "\nAgent One:\n";
    agent1.NodeInfo();

    std::cout << "\nAgent Two:\n";
    agent2.NodeInfo();

    std::cout << "\nHuman User:\n";
    human.NodeInfo();

    std::cout << "\nLogger:\n";
    logger.NodeInfo();

    std::cout << "\nAll demo tests completed.\n";

    return 0;
}
