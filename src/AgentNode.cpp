#include <string>
#include <vector>
#include <iostream>
#include <queue>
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
    
    taskqueue.push(frame);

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

//this resets the agent to the default with empty taskQueue only called my emergency stop
void AgentNode::emegencyResetAgent(){
    resetAgent();
    while (!taskqueue.empty()){
        taskqueue.pop();
    }
    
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
    
    currentState = NodeState::Stopping;

    std::cout << getName() 
    << " Emergency Stopped Exececution " 
    << currentTaskID << std::endl;

    emegencyResetAgent();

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
    if (currentState == NodeState::Idle){
        return;
    }

    //dont stop my current task matches if it doesn't match my taskID 
    if (frame.task_id != myTaskID()){
        return;
    }
    currentState = NodeState::Stopping;

    std::cout << getName() 
    << " stopping exececution " 
    << currentTaskID << std::endl;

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
void AgentNode::replace_task(int target, const std::string& prompt) {
    CANFrame frame(target, CANFrame::MsgType::ReplaceTask, getID(), myTaskID(), prompt);
    request_transmission(frame);
}

void AgentNode::handle_replace_task(const CANFrame &frame){
    if (frame.target_id != getID()){
        return;
    }

    if (currentState != NodeState::Working) {
        return;
    }
    
    currentState = NodeState::Working;

    std::cout << getName() << " old prompt was: " << currentPrompt;

    currentPrompt = frame.prompt;

    if (llm && pool) {
        // A call for the old prompt may already be in flight on a worker.
        // Bumping the generation routes that stale result into the
        // existing discard path in handle_async_completion(), and
        // re-dispatching starts a fresh call for the refined prompt under
        // the SAME currentTaskID — ReplaceTask refines, it does not
        // create a new task.
        ++taskGeneration;
        dispatchAsyncTask();
        std::cout << getName()
        << ":: Prompt refined to;  "
        << currentPrompt << ", re-dispatched" << std::endl;
    } else {
        // Sync mode has no interleaving window: executeCurrentTask() only
        // reads currentPrompt at the top of its next loop iteration.
        std::cout << getName()
        << ":: Prompt refined to;  "
        << currentPrompt << std::endl;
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
    taskqueue.pop();

    handle_new_task(nextFrame);
}

void AgentNode::completeCurrentTask() {
    std::cout << getName()
              << " completed task "
              << currentTaskID
              << std::endl;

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
            std::cout << getName() << " task " << currentTaskID
                      << " failed: " << result.error << std::endl;
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, "[error] " + result.error);
            // One bad task must not brick the agent: recover and keep going.
            resetAgent();
        }

        if (taskqueue.empty()) {
            break;
        }
        CANFrame nextFrame = taskqueue.front();
        taskqueue.pop();
        startTask(nextFrame);
    }
}

//Hands the active task to the worker pool and returns at once; the bus
//thread stays free while the model call runs. The generation stamp lets a
//stop that lands mid-call invalidate the result.
void AgentNode::dispatchAsyncTask(){
    const int generation = taskGeneration;
    const std::string prompt = currentPrompt;
    const std::shared_ptr<const LLMClient> client = llm;
    const bool queued = pool->enqueue([this, client, prompt, generation]{
        LLMClient::Result result = client->complete(prompt);
        deliver_async_result(std::move(result), generation);
    });

    if (!queued) {
        // The pool has started shutting down: nothing will ever complete
        // this task, so it must not stay parked in Working forever.
        std::cout << getName() << " task " << currentTaskID
                  << " not executed: agent shutting down" << std::endl;
        create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                     currentTaskID,
                     "[error] agent shutting down; task not executed");
        resetAgent();
        runNextTask();
    }
}

//Runs on a pool worker: the ONLY agent state it touches is the mutex-
//guarded completion deque; everything else belongs to the bus thread.
void AgentNode::deliver_async_result(LLMClient::Result result, int generation){
    {
        std::lock_guard<std::mutex> lock(completionMutex);
        completions.emplace_back(generation, std::move(result));
    }
    signal_async_ready();
}

//Runs on the bus thread: report each parked result to its requester —
//unless the task was stopped while the call was in flight (stale
//generation), in which case the result is discarded.
void AgentNode::handle_async_completion(){
    while (true){
        int generation = -1;
        LLMClient::Result result;
        {
            std::lock_guard<std::mutex> lock(completionMutex);
            if (completions.empty()){
                return;
            }
            generation = completions.front().first;
            result = std::move(completions.front().second);
            completions.pop_front();
        }

        if (generation != taskGeneration ||
            currentState != NodeState::Working){
            std::cout << getName()
                      << " discarded a result for a stopped task" << std::endl;
            continue;
        }

        if (result.ok){
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, result.content);
            completeCurrentTask();
        } else {
            std::cout << getName() << " task " << currentTaskID
                      << " failed: " << result.error << std::endl;
            create_frame(currentTaskSender, CANFrame::MsgType::AgentResult,
                         currentTaskID, "[error] " + result.error);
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
