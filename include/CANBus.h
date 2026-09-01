#ifndef CANBUS_H
#define CANBUS_H

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "CANFrame.h"

/*this is the CANBus class it represents the physical bus and the wires that make up the bus.
- this represents the shared network between all the nodes on the bus.
- knows which nodes are connected
- coordinates simultaneous transmission attempts
-determines the arbitratrion winner
- distributes the transmitted frame tpo every connected node

*/

class CANNode;

enum class BusState {
    Idle,
    Transmitting,
    NodesProcessing
};

class CANBus{
	public:
	//creates a bus with a name given
	CANBus(std::string name);

	// offline/tick mode only — same caller's-thread contract as
	// CANNode::NodeInfo(); do not call while the bus thread is running.
	//prints the bus with the provided display name
	void CANBusPrint();

	//adds a node to the network to and gives the node arefernce to this bus
	void connect_node(CANNode* node);

	//places a frame into arbitration priority queue changes the state of the bus
	void arbitrate(const CANFrame &frame);

	//returns the current state of the bus
	BusState state() const;

	//returns the name of the bus
	const std::string& getBusName() const;

	//advances the simulation by one bus phase
	void tick();

	//starts the always-on bus thread (event-driven: sleeps until work
	//arrives). No-op if already running. Do not mix with manual tick().
	//start()/stop() are meant to be called from a single owning thread;
	//concurrent start/stop calls from multiple threads are not supported.
	void start();

	//signals the bus thread to finish and joins it. Idempotent; also run
	//by the destructor. Frames still queued when stop() runs remain queued
	//and are delivered if the bus is started again.
	void stop();

	//true while the bus thread is running
	bool isRunning() const;

	//thread-safe: called from worker threads when a node's async work is
	//done; the bus thread will call that node's handle_async_completion().
	void post_ready(CANNode* node);

	~CANBus();


	private:

	//removes the highest priority frame and broadcasts to all connected nodes
	void transmit();

	//Allows every connected node to process one queued message
	void nodesProcessMsg();

	//this needs to check if the bus is busy and if it is not then it needs to broadcast the frame to all connected nodes.
	void broadcast_frame(const CANFrame &frame);

	std::string printState() const;

	//the always-on loop body run by busThread
	void run_loop();

	//all of the nodes connected to the CANBUS
	std::vector<CANNode *> connectedNodes;

	//arbitration is solved by the inverted < between MsgTypes in a Frame
	std::priority_queue<CANFrame> arbitration;

	//guards arbitration, readyNodes and stopping; busCv wakes the loop
	mutable std::mutex busMutex;
	std::condition_variable busCv;
	std::deque<CANNode*> readyNodes;
	std::thread busThread;
	bool stopping = false;
	std::atomic<bool> threadRunning{false};

	std::atomic<BusState> myState{BusState::Idle};
	std::string BusName;
};

#endif