# Decentralized Multi-Agent AI Orchestration via CAN Bus Architecture

## 1. Project Overview & Inspiration
This project aims to solve the orchestration bottleneck in multi-agent AI systems. Traditional AI frameworks (like LangChain) rely on centralized, synchronous scripts that are computationally heavy and brittle. Inspired by hardware networking protocols (specifically MQTT and automotive Controller Area Networks), this project implements a **decentralized, priority-driven event broker** in C++.

By separating the "control plane" (C++ message routing) from the "compute plane" (LLM generation via HTTP), the system can asynchronously manage thousands of agents with near-zero CPU overhead.

## 2. System Architecture
The system models a hardware Controller Area Network (CAN):
*   **The Wire (`CANBus`)**: A central dispatcher that acts as the physical network. It has no knowledge of AI or prompts; it simply arbitrates and broadcasts frames.
*   **The Nodes (`AgentNode` / `CANNode`)**: Independent software actors. Each node maintains its own state (`Idle`, `Working`, `Stopping`, `Error`, `Completed`) and asynchronous task queue.
*   **The Messages (`CANFrame`)**: Lightweight data packets containing a Target ID, a Sender ID, an Enum Identifier for priority, and a string payload (the LLM prompt).

## 3. Core Data Structures 

### A. The Arbitration Engine: `std::priority_queue` (Max-Heap)
In a physical CAN bus, arbitration happens electrically bit-by-bit. In this software implementation, arbitration is modeled using a **Priority Queue** backed by a Max-Heap. 
*   **Implementation**: A custom `operator<` was defined in `CANFrame` to invert the comparison. Lower Enum values (e.g., `EmergencyStop = 0x001`) evaluate as "greater than" higher values (e.g., `NewTask = 0x100`).
*   **Result**: When `CANBus::tick()` processes the queue, it performs an **O(1)** lookup to find the most critical message, and an **O(log N)** operation to pop it and rebalance the heap, ensuring high-priority system commands always bypass standard agent chatter.

### B. Node Inboxes: The Danger of `std::vector`
Initially, agents stored incoming messages in a `std::vector`. When an agent processed a message, it called `vector.erase(vector.begin())`.
*   **The Algorithmic Flaw**: Erasing from the front of an array is an **O(N)** operation because all subsequent elements must be shifted in memory. In a stress test with 5,000 agents processing 100,000 messages, this resulted in trillions of memory shift operations, causing the system to hang.
*   **The Fix**: Refactoring the inbox to a `std::priority_queue` (or `std::queue`) changed the pop operation to **O(log N)** (or **O(1)**), instantly resolving the computational bottleneck.

## 4. Algorithmic Optimizations & Memory Management

### Simulating a "Hardware Filter"
A major challenge encountered during stress testing was **Heap Allocation Explosion**. 
*   **The Issue**: The `CANBus` broadcasted messages to all 5,000 nodes. Every node pushed the message into its inbox. Because `CANFrame` contains a `std::string`, this forced a heap allocation. Broadcasting 100,000 messages across 5,000 nodes forced **500 million heap allocations**, consuming upwards of 50GB of RAM and crashing the OS via swap thrashing.
*   **The Solution**: Replicating a physical CAN transceiver's "hardware filter". By placing an O(1) conditional check (`if (frame.target_id != id && frame.target_id != 0) return;`) at the very top of `CANNode::receive_frame`, messages are discarded *before* being pushed to the queue. 
*   **Result**: Memory allocations were reduced from **O(N * M)** (Nodes * Messages) down to strictly **O(M)**.

## 5. Stress Test Results
To prove the viability of C++ as a lightweight control plane, a stress test was executed on the finalized data structures:
*   **Total Agents on Bus**: 5,000
*   **Total Messages Routed**: 100,000
*   **Total Execution Time**: 8.2 seconds
*   **Throughput**: ~12,081 messages per second (Single-Threaded)

This throughput drastically outpaces the physical limitations of real-world automotive CAN networks (which max out around ~2,000 msgs/sec), proving the architecture is perfectly suited to route heavy AI traffic without becoming the bottleneck.

## 6. Future Expansion (Distributed Networking)
Because targets are designated by abstract Integer IDs rather than memory pointers, the system is fully decoupled. Future iterations can replace the local `CANBus` with a Network Broker (like MQTT or Redis), allowing nodes to exist on entirely different computers. 

For example, a low-power machine (like a Raspberry Pi) can run the C++ orchestration bus, while distributing computational tasks via HTTP to a MacBook Air running an 8-Billion parameter LLM and a Gaming PC running a fast 7-Billion parameter LLM.

## 7. Running with a real LLM
The bus executes tasks against any OpenAI-compatible chat completions
endpoint. Configure it entirely through environment variables — the same
binary works with local open-source models and hosted foundation APIs:

    # local Ollama
    export LLM_BASE_URL=http://localhost:11434/v1
    export LLM_MODEL=llama3.1:8b
    make run

    # hosted OpenAI
    export LLM_BASE_URL=https://api.openai.com/v1
    export LLM_MODEL=gpt-4o-mini
    export LLM_API_KEY=sk-...
    make run

With the variables unset, `make run` executes the original offline routing
demo. See `.env.example` for more provider examples. Building requires
libcurl (preinstalled on macOS; `apt install libcurl4-openssl-dev` on
Debian/Ubuntu).

In live mode the bus runs as an always-on background thread — no manual
stepping — and model calls execute on a small worker pool, so a slow or
hung endpoint never blocks message routing (an emergency stop issued while
a call is in flight abandons the task: its result is discarded when the
call finally returns, but the worker stays occupied with that call until
it completes or `LLM_TIMEOUT_MS` elapses). Ctrl-C shuts the demo down
cleanly. Run `make tsan` to execute the threaded test suite under
ThreadSanitizer.

In live mode, every task an executing agent handles ends in exactly one `AgentResult` frame back to its requester — success, `[error]` failure, stopped, or cancelled — except for three documented shutdown cases: a completion racing bus shutdown, a pool-accepted job silently discarded when `ThreadPool::shutdown()` starts before a worker picks it up (see `include/ThreadPool.h`), or a task still sitting in an agent's own queue when the bus stops — never dispatched, so neither of the other two cases covers it — which is dropped with no result and no ledger record. Every terminal outcome that IS reached is also recorded to a queryable ledger — `AgentNode::finished_history()`, a `{taskID, TaskOutcome}` list in finish order (`TaskOutcome` is `Completed`, `Failed`, `Stopped`, or `Cancelled`) — which is what the live demo's TASK LIFECYCLE SUMMARY prints at shutdown. The `stop_task` operation can cancel a task that is still queued (not yet executing), removing it from the queue before execution begins.

An async task's execution duration is bounded by `LLM_TIMEOUT_MS` (a timeout on the HTTP call itself). A task-level watchdog timer is deferred per issue #3's own text; it requires the timer facility deferred from issue #2's scope, and would provide a separate stop mechanism that interrupts a task after a specified deadline even if the model call has not yet timed out.
