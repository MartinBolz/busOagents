#include <string>
#include <vector>
#include <iostream>
#include <utility>

#include "../include/CANBus.h"
#include "../include/CANNode.h"
#include "../include/CANFrame.h"
#include "../include/AgentNode.h"
#include "../include/ThreadPool.h"

AgentNode::AgentNode(int id, const std::string& name,
                     std::shared_ptr<const LLMClient> llm, ThreadPool* pool)
    : CANNode(id, name), llm(std::move(llm)), pool(pool) {}

AgentNode::NodeState AgentNode::state() const {
    return currentState;
}

std::vector<AgentNode::FinishedTask> AgentNode::finished_history() const {
    std::lock_guard<std::mutex> lock(historyMutex);
    return finishedTasks;
}

void AgentNode::recordOutcome(int taskID, TaskOutcome outcome) {
    std::lock_guard<std::mutex> lock(historyMutex);
    finishedTasks.push_back(FinishedTask{taskID, outcome});
}

//sending new task to an a target on the bus
int AgentNode::new_task(int target, const std::string& prompt) {
    int taskID = nextTask();

    //remember that each CANNode gets assigned a unique ID when an AgentNode is created.
    CANFrame frame(target, CANFrame::MsgType::NewTask, getID(), taskID, prompt);
    request_transmission(frame);
    return taskID;
}

//moves the agent from Idle to Working on the task carried by the frame
void AgentNode::startTask(const CANFrame& frame){
    currentState = NodeState::Working;

    currentTaskID = frame.task_id;
    currentPrompt = frame.prompt;
    currentTaskSender = frame.sender;

    std::cout << getName()
    << " now exececuting "
    << currentTaskID
    << " : "
    << currentPrompt << std::endl;
}

//processing and changes internal states of the agent like TaskID and the prompt
//this updates the state of the agent and runs the next task
void AgentNode::handle_new_task(const CANFrame& frame){
    if (currentState == NodeState::Idle){
        startTask(frame);
        if (llm && pool){
            dispatchAsyncTask();
        } else if (llm){
            executeCurrentTask();
        }
        return;
    }
    
    taskqueue.push_back(frame);

    std::cout << getName()
    << " queued task "
    << frame.task_id
    << std::endl;
}

//this resets the agent to its default along with keeping its taskQueue
void AgentNode::resetAgent(){
    currentPrompt = "";
    currentTaskID = -1;
    currentTaskSender = -1;
    currentState = NodeState::Idle;
    ++taskGeneration;  // invalidates any model call still in flight
}

//stop everything on the bus and reset agents
//the controller/human agent must reassign each tasks to the agents after this 
void AgentNode::emergencyStop(){
    //the target is zero meaning it is for all agents on the bus
    CANFrame frame(0, CANFrame::MsgType::EmergencyStop, getID(), -1, "");
    request_transmission(frame);
}

void AgentNode::handle_emergency_stop(const CANFrame& frame){
    //dont stop the task if its not my Id and is not an emergency stop target 
    if (frame.target_id != getID() && frame.target_id != 0){
        return;
    }
    
    // The Working-check's print and the state transition both live inside
    // this guard now — an idle agent hit by a broadcast emergency stop has
    // no active task to report, record, or transition through Stopping
    // for. currentState = Stopping brackets the emission below the same
    // way handle_stop_task's does (state flips, THEN the print/emit/record
    // that describe what's being stopped), so it's live state for the
    // window between here and resetAgent() below, not the dead
    // immediately-overwritten assignment this used to be.
    if (currentState == NodeState::Working) {
        std::cout << getName()
        << " Emergency Stopped Exececution "
        << currentTaskID << std::endl;
        currentState = NodeState::Stopping;
        if (llm) {
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, "[error] task stopped before completion");
        }
        recordOutcome(currentTaskID, TaskOutcome::Stopped);
    }
    // Queued tasks never started; tell each requester rather than
    // silently vanishing them. Fields are read and the frame popped BEFORE
    // create_frame() runs (rather than held across it via a reference/
    // iterator into taskqueue), so nothing here depends on the bus being
    // non-reentrant — mirrors handle_stop_task's queued-cancel shape.
    while (!taskqueue.empty()) {
        const int cancelledID = taskqueue.front().task_id;
        const int submitter = taskqueue.front().sender;
        taskqueue.pop_front();
        if (llm) {
            create_frame(submitter, CANFrame::MsgType::AgentResult,
                         cancelledID, "[error] task cancelled by emergency stop");
        }
        recordOutcome(cancelledID, TaskOutcome::Cancelled);
    }

    // Queue was already drained (with notification) above; resetAgent()
    // only needs to clear the active-task fields and bump the generation.
    resetAgent();

}

//this sends stop_task to a target and sends it onto the bus.
void AgentNode::stop_task(int target, int taskID){
    CANFrame frame(target, CANFrame::MsgType::StopTask, getID(), taskID, "");
    request_transmission(frame);

}


void AgentNode::handle_stop_task(const CANFrame& frame){
    //dont stop the task if its not for me
    if (frame.target_id != getID()){
        return;
    }
    
    //dont stop the task if I am idle
    // Idle implies an empty queue — every resetAgent() caller drains or
    // refills via runNextTask().
    if (currentState == NodeState::Idle){
        return;
    }

    // Not the active task: it may still be waiting in the queue.
    //
    // Protocol note: task IDs are per-sender counters (see next_task_id),
    // not globally unique — two different submitters can each have a
    // queued task numbered, say, 0. This search matches on task_id alone
    // (first match wins), so a StopTask naming an ID that collides across
    // submitters could in principle cancel the wrong submitter's queued
    // task. This is a pre-existing ambiguity in the wire protocol itself
    // (StopTask/ReplaceTask frames never carry the target task's original
    // sender), not something introduced or fixed here — documented, not
    // redesigned.
    if (frame.task_id != myTaskID()) {
        for (auto it = taskqueue.begin(); it != taskqueue.end(); ++it) {
            if (it->task_id != frame.task_id) {
                continue;
            }
            // Fields read and the frame erased BEFORE create_frame() runs —
            // held across it, an iterator into taskqueue would only be
            // safe today because the bus is non-reentrant; this shape
            // doesn't depend on that staying true.
            const int cancelledID = it->task_id;
            const int submitter = it->sender;
            taskqueue.erase(it);
            std::cout << getName() << " cancelled queued task "
                      << cancelledID << std::endl;
            if (llm) {
                create_frame(submitter, CANFrame::MsgType::AgentResult,
                             cancelledID, "[error] task cancelled while queued");
            }
            recordOutcome(cancelledID, TaskOutcome::Cancelled);
            return;
        }
        return;  // unknown id: silent no-op, as for a wrong active id
    }
    currentState = NodeState::Stopping;

    std::cout << getName()
    << " stopping exececution "
    << currentTaskID << std::endl;

    if (llm) {
        create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                     currentTaskID, "[error] task stopped before completion");
    }
    recordOutcome(currentTaskID, TaskOutcome::Stopped);

    resetAgent();

    runNextTask();
}

/*
        EmergencyStop = 0x001,
        StopTask = 0x010,
        ReplaceTask = 0x020,
        NewTask = 0x100,
        AgentResult = 0x200,
        ReviewRequest = 0x300,
        nullMsg = 0xFFF
*/

//this sends a message to a target on the bus to replace its current prompt
//replace task is only used to refine a prompt, not to pivot to a new task so it will keep the same taskID
//taskID must be the task this refines (like stop_task) — the SENDER's own
//current task is a different task entirely and must never be substituted
//for it (that was the bug: a stale sender ID collided with an unrelated
//in-flight task on the target and clobbered it).
void AgentNode::replace_task(int target, int taskID, const std::string& prompt) {
    CANFrame frame(target, CANFrame::MsgType::ReplaceTask, getID(), taskID, prompt);
    request_transmission(frame);
}

void AgentNode::handle_replace_task(const CANFrame &frame){
    if (frame.target_id != getID()){
        return;
    }

    //dont refine a task that isn't my current one — a refinement meant for
    //an already-completed task must not be applied to whatever task I
    //picked up next.
    if (frame.task_id != myTaskID()){
        return;
    }

    if (currentState != NodeState::Working) {
        return;
    }

    currentState = NodeState::Working;

    std::cout << getName() << " old prompt was: " << currentPrompt << std::endl;

    currentPrompt = frame.prompt;
    const std::string refinedPrompt = currentPrompt;

    if (llm && pool) {
        // A call for the old prompt may already be in flight on a worker.
        // Bumping the generation routes that stale result into the
        // existing discard path in handle_async_completion(), and
        // re-dispatching starts a fresh call for the refined prompt under
        // the SAME currentTaskID — ReplaceTask refines, it does not
        // create a new task.
        ++taskGeneration;
        const bool redispatched = dispatchAsyncTask();
        // dispatchAsyncTask() may have reset the agent (pool refused the
        // enqueue) before returning, which clears currentPrompt — log from
        // refinedPrompt, captured above, so this is accurate either way.
        if (redispatched) {
            std::cout << getName()
            << ":: Prompt refined to;  "
            << refinedPrompt << ", re-dispatched" << std::endl;
        } else {
            std::cout << getName()
            << ":: Prompt refined to;  "
            << refinedPrompt
            << ", but the agent is shutting down; task abandoned"
            << std::endl;
        }
    } else {
        // Reachable only in offline mode (no llm at all — the prompt is
        // stored but never executed). In sync mode (llm without pool) the
        // handler can never observe Working here: handle_new_task() runs
        // executeCurrentTask() to completion synchronously, so by the time
        // any later frame — including this ReplaceTask — is processed, the
        // agent has already drained back to Idle and the guard above would
        // already have returned.
        std::cout << getName()
        << ":: Prompt refined to;  "
        << refinedPrompt << std::endl;
    }
}

int AgentNode::myTaskID(){
    return currentTaskID;
}

//this only increments the next_task_id and returns it used for sending messages and keeping track of stuff
int AgentNode::nextTask(){
    return next_task_id++;
}

void AgentNode::runNextTask(){
    if (currentState != NodeState::Idle){
        return;
    }

    if (taskqueue.empty()){
        return;
    }

    CANFrame nextFrame = taskqueue.front();
    taskqueue.pop_front();

    handle_new_task(nextFrame);
}

void AgentNode::completeCurrentTask() {
    currentState = NodeState::Completed;

    std::cout << getName()
              << " completed task "
              << currentTaskID
              << std::endl;

    recordOutcome(currentTaskID, TaskOutcome::Completed);
    resetAgent();
}

//runs the active task against the configured model, sends the result back
//to whoever assigned the task, then completes and drains the queue.
//Synchronous by design for v1: the run-loop issue (#2) makes this async.
//The drain is a loop, not recursion: recursing through runNextTask ->
//handle_new_task would grow the stack by one frame per queued task.
void AgentNode::executeCurrentTask() {
    while (currentState == NodeState::Working) {
        LLMClient::Result result = llm->complete(currentPrompt);

        if (result.ok) {
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, result.content);
            completeCurrentTask();
        } else {
            currentState = NodeState::Error;
            std::cout << getName() << " task " << currentTaskID
                      << " failed: " << result.error << std::endl;
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, "[error] " + result.error);
            recordOutcome(currentTaskID, TaskOutcome::Failed);
            // One bad task must not brick the agent: recover and keep going.
            resetAgent();
        }

        if (taskqueue.empty()) {
            break;
        }
        CANFrame nextFrame = taskqueue.front();
        taskqueue.pop_front();
        startTask(nextFrame);
    }
}

//Hands the active task to the worker pool and returns at once; the bus
//thread stays free while the model call runs. The generation stamp lets a
//stop that lands mid-call invalidate the result. Returns whether the task
//active at entry (before any refusal-driven draining below) was accepted.
//
//Iterative, not recursive: if the pool has started shutting down, every
//task still queued is drained by this same loop instead of bouncing
//through resetAgent() -> runNextTask() -> handle_new_task() ->
//dispatchAsyncTask(), which would grow the stack by one frame per queued
//task — the same hazard executeCurrentTask()'s own comment calls out for
//the sync path.
bool AgentNode::dispatchAsyncTask(){
    bool firstTaskQueued = false;
    bool first = true;

    while (true) {
        const int generation = taskGeneration;
        const int taskID = currentTaskID;
        const std::string prompt = currentPrompt;
        const std::shared_ptr<const LLMClient> client = llm;
        const bool queued = pool->enqueue([this, client, prompt, generation, taskID]{
            LLMClient::Result result = client->complete(prompt);
            deliver_async_result(std::move(result), generation, taskID);
        });

        if (first) {
            firstTaskQueued = queued;
            first = false;
        }

        if (queued) {
            return firstTaskQueued;
        }

        // The pool has started shutting down: nothing will ever complete
        // this task, so it must not stay parked in Working forever. This
        // is accurate whether or not an earlier call for this same task
        // already ran (e.g. a ReplaceTask re-dispatch) — either way, no
        // result is now coming.
        currentState = NodeState::Error;
        std::cout << getName() << " task " << currentTaskID
                  << " abandoned: agent shutting down" << std::endl;
        create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                     currentTaskID,
                     "[error] agent shutting down; task abandoned without a result");
        recordOutcome(currentTaskID, TaskOutcome::Failed);
        resetAgent();

        if (taskqueue.empty()) {
            return firstTaskQueued;
        }
        CANFrame nextFrame = taskqueue.front();
        taskqueue.pop_front();
        startTask(nextFrame);
        // Loop back and try to enqueue this next task.
    }
}

//Runs on a pool worker: the ONLY agent state it touches is the mutex-
//guarded completion deque; everything else belongs to the bus thread.
void AgentNode::deliver_async_result(LLMClient::Result result, int generation,
                                      int taskID){
    {
        std::lock_guard<std::mutex> lock(completionMutex);
        completions.push_back(Completion{generation, taskID, std::move(result)});
    }
    signal_async_ready();
}

//Runs on the bus thread: report each parked result to its requester —
//unless the task was stopped while the call was in flight (stale
//generation), in which case the result is discarded.
void AgentNode::handle_async_completion(){
    while (true){
        int generation = -1;
        int discardedTaskID = -1;
        LLMClient::Result result;
        {
            std::lock_guard<std::mutex> lock(completionMutex);
            if (completions.empty()){
                return;
            }
            generation = completions.front().generation;
            discardedTaskID = completions.front().taskID;
            result = std::move(completions.front().result);
            completions.pop_front();
        }

        if (generation != taskGeneration ||
            currentState != NodeState::Working){
            // Fires both when a task was stopped outright and on the
            // ordinary ReplaceTask-mid-flight path, where the stale
            // generation belongs to a prompt that has since been
            // superseded — not necessarily a "stopped" task. discardedTaskID
            // is the task this specific result was dispatched for (stamped
            // at dispatch time), which may differ from currentTaskID if the
            // agent has already moved on to a later task by the time this
            // stale result arrives.
            std::cout << getName()
                      << " discarded a stale result (task stopped or "
                      << "prompt superseded) — discarded task "
                      << discardedTaskID << ", result generation "
                      << generation << ", current generation "
                      << taskGeneration << ", current task " << currentTaskID
                      << std::endl;
            continue;
        }

        if (result.ok){
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, result.content);
            completeCurrentTask();
        } else {
            currentState = NodeState::Error;
            std::cout << getName() << " task " << currentTaskID
                      << " failed: " << result.error << std::endl;
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, "[error] " + result.error);
            recordOutcome(currentTaskID, TaskOutcome::Failed);
            resetAgent();
        }

        runNextTask();  // Idle now; starts (and dispatches) the next queued task
    }
}


//process frame rejects messages that are not designated for the AgentNode instance
void AgentNode::process_frame(const CANFrame& frame){
    if (frame.target_id != getID() && frame.target_id != 0){
        return;
    }

    logProcessedMsgQueue.push_back(frame);

    switch (frame.identifier)
    {
        case CANFrame::MsgType::EmergencyStop:
            handle_emergency_stop(frame);
            break;

        case CANFrame::MsgType::NewTask:
            handle_new_task(frame);
            break;
        
        case CANFrame::MsgType::StopTask:
            handle_stop_task(frame);
            break;
        
        case CANFrame::MsgType::ReplaceTask:
            handle_replace_task(frame);
            break;

        case CANFrame::MsgType::ReviewRequest:
            std::cout << "\t reviewing request not implemented yet: but will send the results of what the agent did researched/solved/planned ect... to another agent" << std::endl;
            break;
        
        case CANFrame::MsgType::AgentResult:
            std::cout << getName() << " received result for task "
                      << frame.task_id << " from agent " << frame.sender
                      << ":\n\t" << frame.prompt << std::endl;
            break;
        
        case CANFrame::MsgType::nullMsg:
            //this should never ever happen will probably have to use an std::optional to replace a nullMSG
            break;

        default:
            break;
    }
}
