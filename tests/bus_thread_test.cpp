#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "../include/CANBus.h"
#include "../include/CANNode.h"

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

// Thread-safe recorder: receive_frame runs on the bus thread while the
// test thread polls count(), so every access goes through the mutex.
class RecordingNode : public CANNode {
public:
    RecordingNode(int id, const std::string& name) : CANNode(id, name) {}

    void receive_frame(const CANFrame& frame) override {
        std::lock_guard<std::mutex> lock(m);
        frames.push_back(frame);
        deliveryThread = std::this_thread::get_id();
    }

    // Exposes the protected sender API for the test.
    void send(int target, CANFrame::MsgType type, int taskId,
              const std::string& data) {
        create_frame(target, type, taskId, data);
    }

    std::size_t count() {
        std::lock_guard<std::mutex> lock(m);
        return frames.size();
    }

    std::thread::id delivery_thread() {
        std::lock_guard<std::mutex> lock(m);
        return deliveryThread;
    }

private:
    std::mutex m;
    std::vector<CANFrame> frames;
    std::thread::id deliveryThread;
};

// Verifies post_ready() routes back to the node on the bus thread.
class AsyncProbeNode : public CANNode {
public:
    AsyncProbeNode(int id, const std::string& name) : CANNode(id, name) {}
    std::atomic<int> completions{0};

private:
    void handle_async_completion() override { ++completions; }
};

} // namespace

int main() {
    // --- A: frame submitted from the main thread is delivered with zero ticks ---
    {
        CANBus bus("ThreadBusA");
        RecordingNode sender(1, "Sender");
        RecordingNode receiver(2, "Receiver");
        bus.connect_node(&sender);
        bus.connect_node(&receiver);

        bus.start();
        CHECK(bus.isRunning());

        sender.send(2, CANFrame::MsgType::NewTask, 7, "hello");
        CHECK(wait_until([&] { return receiver.count() == 1; },
                         std::chrono::milliseconds(2000)));
        CHECK(receiver.delivery_thread() != std::this_thread::get_id());

        bus.stop();
        CHECK(!bus.isRunning());
    }

    // --- B: post_ready() invokes handle_async_completion on the bus thread ---
    {
        CANBus bus("ThreadBusB");
        AsyncProbeNode probe(1, "Probe");
        bus.connect_node(&probe);
        bus.start();

        bus.post_ready(&probe);
        bus.post_ready(&probe);
        CHECK(wait_until([&] { return probe.completions.load() == 2; },
                         std::chrono::milliseconds(2000)));
        bus.stop();
    }

    // --- C: stop is idempotent and the bus restarts cleanly ---
    {
        // sender/receiver must be declared (and thus constructed) BEFORE
        // bus: locals are destroyed in reverse order, so this makes ~CANBus
        // run first at scope exit. That stops and joins the bus thread
        // before the nodes it might still be delivering to are destroyed —
        // otherwise wait_until below can return the instant receive_frame()
        // bumps count() mid-broadcast, while the bus thread is still inside
        // nodesProcessMsg() touching receiver, racing its destruction.
        RecordingNode sender(1, "Sender");
        RecordingNode receiver(2, "Receiver");
        CANBus bus("ThreadBusC");
        bus.connect_node(&sender);
        bus.connect_node(&receiver);

        bus.start();
        bus.stop();
        bus.stop();  // no-op, must not hang or crash
        bus.start();
        sender.send(2, CANFrame::MsgType::NewTask, 1, "again");
        CHECK(wait_until([&] { return receiver.count() == 1; },
                         std::chrono::milliseconds(2000)));
        // Scope exit: ~CANBus must stop() without a hang.
    }

    if (failures == 0) std::printf("bus_thread_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
