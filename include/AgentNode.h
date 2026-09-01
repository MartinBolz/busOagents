#ifndef AGENTNODE_H
#define AGENTNODE_H

#include "CANNode.h"
#include "LLMClient.h"
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

class ThreadPool;

class AgentNode : public CANNode {
public:
    // llm may be null: the agent then routes and queues tasks but does not
    // execute them (offline mode — used by the stress test and old demo).
    // pool may be null: with an llm but no pool, execution is synchronous
    // (v1 behavior). With both, the model call runs on a pool worker and
    // the bus thread stays free.
    AgentNode(int id, const std::string& name,
              std::shared_ptr<const LLMClient> llm = nullptr,
              ThreadPool* pool = nullptr);

    // Creates and submits a NewTask frame for another agent.
    // target: ID of the agent receiving the task.
    // prompt: description of the work to perform.
    // Returns the task ID assigned by this sender.
    int new_task(
        int target,
        const std::string& prompt
    );

    // Broadcasts an emergency-stop frame to every agent on the bus.
    // Receiving agents stop their current task and clear queued tasks.
    void emergencyStop();

    // Requests that a target agent stop a particular task: its current
    // task if taskID matches, otherwise a matching task still waiting in
    // its own queue (cancelled there before it ever executes). The target
    // ignores the request if taskID matches neither.
    void stop_task(int target, int taskID);

    

    // Tells a target agent to refine its active task's prompt without
    // pivoting to a different task. taskID identifies which of the
    // target's tasks this refines (mirrors stop_task's signature); the
    // target ignores the request if taskID is not its current task.
    void replace_task(
        int target,
        int taskID,
        const std::string& prompt
    );

    enum class NodeState{
	    Idle, //No active task
		Working, //Currently Working on a task
		Stopping, //Transition away from a task
		Error, //error orrcured
		Completed //current task completed waiting next task
	};

    // Current lifecycle state, exposed for tests and monitoring.
    NodeState state() const;

    // Terminal outcome of a task this agent finished with, in finish order.
    //   Completed — the task ran and returned a result.
    //   Failed    — the model call errored, or the task was abandoned
    //               undispatched at pool shutdown (both are executed-path
    //               failures — the task was at least attempted).
    //   Stopped   — an explicit stop_task or an emergency stop hit the
    //               task while it was active.
    //   Cancelled — the task was removed from the queue before it ever
    //               started (explicit stop_task or emergency stop).
    enum class TaskOutcome { Completed, Failed, Stopped, Cancelled };
    struct FinishedTask {
        int taskID;
        TaskOutcome outcome;
    };

    // Thread-safe snapshot of every task this agent has finished with, in
    // finish order. The bus thread appends; any thread may read. Grows
    // unbounded for the life of the agent — a long-lived monitor should
    // snapshot sparingly rather than poll tightly; a bounded/cursor-based
    // history is a named follow-on, not implemented here.
    std::vector<FinishedTask> finished_history() const;

private:
    // Runs the active task through the LLM, reports the result to the
    // task's sender, then completes and iteratively drains the queue.
    void executeCurrentTask();

    // Moves the agent from Idle to Working on the task carried by the frame.
    void startTask(const CANFrame& frame);

    std::shared_ptr<const LLMClient> llm;

    // bus thread only (tick/sync mode: main thread)
    // Who assigned the active task; AgentResult frames go back to them.
    int currentTaskSender = -1;

    // Logs completion and resets the agent; the result frame for the
    // just-finished task is emitted by the caller, executeCurrentTask,
    // which also drives the next queued task.
    void completeCurrentTask();

    // Bus-thread side: append a terminal outcome to the history.
    void recordOutcome(int taskID, TaskOutcome outcome);

    // Guards finishedTasks — written on the bus thread, read via
    // finished_history() from any thread (same pattern as completions).
    mutable std::mutex historyMutex;
    std::vector<FinishedTask> finishedTasks;

    //these handles are for reacting to a frame and to are dispatched by process frame!
    void handle_new_task(const CANFrame& frame);
    void handle_stop_task(const CANFrame& frame);
    void handle_replace_task(const CANFrame& frame);
    void handle_emergency_stop(const CANFrame& frame);


    //process frame dispatches the handles for the appropriate command sent across the CANbus
    //it rejects messages that are not designated for the AgentNode instance
    void process_frame(const CANFrame& frame) override;

    //returns the current taskID
    int myTaskID();
    
    //returns the nextTaskId by incrementing when a new task is called
    int nextTask();

    // Pops the next queued task and begins it when the agent is idle;
    // run after a stopping event or when a completed event happens.
    void runNextTask();

    //this resets the agent to the default keeps its taskQueue
    void resetAgent();

    // Hands the active task to the worker pool; the completion returns on
    // the bus thread via handle_async_completion(). Returns whether the
    // task active at entry was accepted by the pool (false means the pool
    // has started shutting down). Iterative, not recursive: on a refusal
    // it also drains any queued tasks itself (see the definition) instead
    // of going through resetAgent() -> runNextTask() -> handle_new_task(),
    // which would grow the stack by one frame per queued task.
    bool dispatchAsyncTask();

    // Worker-thread side: parks the finished result and pokes the bus.
    // taskID is the task this call was dispatched for, stamped at dispatch
    // time (see dispatchAsyncTask()) — carried through so a discard log in
    // handle_async_completion() can name the task a thrown-away result
    // belonged to, even after currentTaskID has already moved on.
    void deliver_async_result(LLMClient::Result result, int generation,
                               int taskID);

    // Bus-thread side: consumes parked results, reports them to the
    // requester, and starts the next queued task.
    void handle_async_completion() override;

    // Non-owning; outlives this agent's in-flight jobs by the shutdown
    // order rule: pool.shutdown() runs before agents are destroyed.
    ThreadPool* pool = nullptr;

    // bus thread only (tick/sync mode: main thread)
    // Bumped by resetAgent() on the bus thread; a completion stamped with
    // an older generation belongs to a stopped task and is discarded.
    int taskGeneration = 0;

    // Guards `completions` — the only agent state a worker thread touches.
    std::mutex completionMutex;

    // One parked result per finished worker call, in delivery order.
    struct Completion {
        int generation;
        int taskID;
        LLMClient::Result result;
    };
    std::deque<Completion> completions;

    //used for keeping state
    std::atomic<NodeState> currentState{NodeState::Idle};

    // currentTaskID gets assigned when it receives a task. Every current
    // reader (myTaskID(), used only from handle_stop_task/handle_replace_task)
    // runs on the bus thread, same as the writers (startTask/resetAgent) —
    // replace_task() no longer reads it cross-thread since it now takes an
    // explicit taskID parameter instead of calling myTaskID() on the
    // sender. Kept atomic anyway, deliberately mirroring currentState: it
    // costs nothing here, and it means a future public accessor (e.g. an
    // external "what task is this agent on" query) stays safe by
    // construction instead of silently reintroducing the same race.
    std::atomic<int> currentTaskID{-1};

    // bus thread only (tick/sync mode: main thread)
    std::string currentPrompt = "";

    // Caller-thread-owned (whichever thread calls new_task()), NOT the bus
    // thread: nextTask() reads and increments it directly, before the
    // resulting frame ever reaches the bus. A node whose new_task() is
    // invoked from more than one thread concurrently would need this
    // atomic; today every AgentNode's new_task() calls come from a single
    // thread.
    //this gets incremented when a new_task is called
    int next_task_id = 0;

    // bus thread only (tick/sync mode: main thread)
    std::deque<CANFrame> taskqueue;

    // bus thread only (tick/sync mode: main thread)
    //this vector stores all the messages from the bus that were processed by the Agent
	std::vector<CANFrame> logProcessedMsgQueue;

};

#endif