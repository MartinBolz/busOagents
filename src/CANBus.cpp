/*this is the CANBus class it represents the physical bus and the wires that make up the bus.
- this represents the shared network between all the nodes on the bus.
- knows which nodes are connected
- coordinates simultaneous transmission attempts
-determines the arbitratrion winner
- distributes the transmitted frame tpo every connected node

*/

#include "../include/CANBus.h"
#include "../include/CANNode.h"

#include <cassert>
#include <iostream>


CANBus::CANBus(std::string name) {
    myState = BusState::Idle;
    BusName = name;

}

// connectedNodes is unsynchronized: it must be fully built before the bus
// thread starts iterating it in broadcast_frame()/nodesProcessMsg(), so
// every connect_node() call must happen before start().
void CANBus::connect_node(CANNode* node) {
    assert(!isRunning());
    connectedNodes.push_back(node);
    node->connectBus(this);
}


//broadcast that frame to all the nodes that are connected to the bus
//The nodes that need this message that share the same targetID of the Frame shares the ID of the node
void CANBus::broadcast_frame(const CANFrame& frame) {
    myState = BusState::Transmitting;


    // Broadcast the frame to all connected nodes except the sender
    for (CANNode* node : connectedNodes) {
        if (node->getID() != frame.sender) {
            node->receive_frame(frame);
        }
    }

    std::cout << BusName
            << printState() << " frame with identifier: "
            << std::hex << static_cast<std::uint16_t>(frame.identifier) << std::dec  
            << " from sender: "<< frame.sender 
            << ", to target: " << frame.target_id
            << ", task_id of: " << frame.task_id
            << std::endl;
}

//this is how the system moves
//tick mode must not be mixed with the bus thread: tick() drives myState
//and the arbitration queue from the caller's thread with no locking beyond
//the arbitration check below, which the bus thread's run_loop() would race.
void CANBus::tick(){
    assert(!isRunning());
    switch(myState){

        //if the bus is idle start transmitting
        case BusState::Idle:
            {
                std::lock_guard<std::mutex> lock(busMutex);
                if (arbitration.empty()){
                    return;
                }
            }
            myState = BusState::Transmitting;
            transmit();
            return;

        //each node processes whats inside its message queue.
        //then all agent updates its status depending on the message that was sent.
        case BusState::NodesProcessing:
            //nodes all process one queued frame
            nodesProcessMsg();
            myState = BusState::Idle;
            return;

        //tramsmission state happens linearly: bus idle -> bus trannsmit msg then Nodes Processing ASAP -> Bus return to Idle
        case BusState::Transmitting:
            return;
    }
}

void CANBus::transmit(){
    CANFrame frame;
    {
        std::lock_guard<std::mutex> lock(busMutex);
        if (arbitration.empty()){
            myState = BusState::Idle;
            return;
        }
        frame = arbitration.top();
        arbitration.pop();
    }
    broadcast_frame(frame);

    //updating the state to NodesProcessing on next tick
    myState = BusState::NodesProcessing;
}

//all the nodes start processing the next message in their inbox based on the priority queue
void CANBus::nodesProcessMsg(){
    for (CANNode* node : connectedNodes){
        node -> process_next_frame();
    }
}


//arbitrate the frame depending on the MsgType this is because arbitration is a priority queue.
//Thread-safe: this is the one entry point worker and main threads share.
void CANBus::arbitrate(const CANFrame &frame){
    {
        std::lock_guard<std::mutex> lock(busMutex);
        arbitration.push(frame);
    }
    busCv.notify_one();

    std::cout << BusName
    << " arbitrated frame "
    << std::hex << static_cast<uint16_t>(frame.identifier) << std::dec
    << " from " << frame.sender << std::endl;
}

BusState CANBus::state() const{
    return myState;
}


const std::string& CANBus::getBusName() const {
    return BusName;
}


std::string CANBus::printState() const {
    switch (myState) {
        case BusState::Idle:
            return "Idle";
        case BusState::Transmitting:
            return "Transmitting";
        case BusState::NodesProcessing:
            return "NodesProcessing";
    }

    return "Unknown";
}

void CANBus::CANBusPrint(){
    std::cout << std::endl << ":::CANBUS PRINTING::::::: " << std::endl;
    std::cout << "Bus Name: " << BusName << std::endl;
    std::cout << "Bus state: " << printState() << std::endl;
    std::cout << "Connected Nodes: " << std::endl;
    for (const auto& node : connectedNodes) {
        std::cout << "\t name: " <<  node->getName() << "  id: " << node->getID() << std::endl;
    }
    std::cout << std::endl;
}

CANBus::~CANBus(){
    stop();
}

void CANBus::start(){
    if (threadRunning.exchange(true)){
        return;
    }
    {
        std::lock_guard<std::mutex> lock(busMutex);
        stopping = false;
    }
    busThread = std::thread(&CANBus::run_loop, this);
}

void CANBus::stop(){
    if (!threadRunning.load()){
        return;
    }
    {
        std::lock_guard<std::mutex> lock(busMutex);
        stopping = true;
    }
    busCv.notify_all();
    if (busThread.joinable()){
        busThread.join();
    }
    threadRunning.store(false);
}

bool CANBus::isRunning() const{
    return threadRunning.load();
}

void CANBus::post_ready(CANNode* node){
    {
        std::lock_guard<std::mutex> lock(busMutex);
        readyNodes.push_back(node);
    }
    busCv.notify_one();
}

//The always-on loop: sleep until a frame or a finished async job arrives,
//handle it, sleep again. Node state is only ever touched from this thread,
//and the mutex is RELEASED around every callback so nodes can arbitrate
//new frames without deadlocking.
void CANBus::run_loop(){
    std::unique_lock<std::mutex> lock(busMutex);
    while (true){
        busCv.wait(lock, [this]{
            return stopping || !arbitration.empty() || !readyNodes.empty();
        });
        if (stopping){
            myState = BusState::Idle;
            return;
        }

        while (!readyNodes.empty()){
            CANNode* node = readyNodes.front();
            readyNodes.pop_front();
            lock.unlock();
            node->handle_async_completion();
            lock.lock();
        }

        if (!arbitration.empty()){
            CANFrame frame = arbitration.top();
            arbitration.pop();
            lock.unlock();
            myState = BusState::Transmitting;
            broadcast_frame(frame);
            myState = BusState::NodesProcessing;
            nodesProcessMsg();
            myState = BusState::Idle;
            lock.lock();
        }
    }
}
