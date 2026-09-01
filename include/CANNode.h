#ifndef CANNODE_H
#define CANNODE_H

#include <vector>
#include <string>
#include <queue>

#include "CANFrame.h"
//forward declaration of the CANBus class
class CANBus;

/*this is the CANNode class 
- represents a node on the bus
- creates and sends messages
- places the frame onto the bus
- monitors the bus during arbitration
- recieves frames from the bus
- decides if the frame is for this node or not

*/
class CANNode{
	friend class CANBus;



	public:
	//paramaterized constructor
	CANNode(const int id, const std::string& name);

	// offline/tick mode only — copies bus-thread-owned state (inbox); do
	// not call while the bus thread is running.
	//this function prints the node info, including the node id, name, and the frames in the transmit and receive queues.
	void NodeInfo();



	//this function is called by the node to request a transmission of a frame onto the bus.
	void request_transmission(const CANFrame & frame);

	//process frame is a virtual function for all of its children
	// Generic CAN nodes do not interpret frames, they only handle sending them out to its children
	virtual void process_frame(const CANFrame &frame);

	//this destructor is virtual so it allows CANNodes children to do specific cleanup when a node is deleted
	virtual ~CANNode() = default;


	//getters

	//returns the name of the node
    const std::string& getName() const;
    
	//returns the name of the bus its attached too
	const std::string& getBusName() const;
	
	//returns the node's unique id
	int getID() const;
	


	protected:
	//this creates a message frame and sends it onto the bus, if the bus is busy then the frame will be queued and sent when the bus is free.
	void create_frame(int target, CANFrame::MsgType msgType, int taskId, const std::string& data);

	//called from a worker thread when this node's async work finished;
	//asks the bus to schedule handle_async_completion() on the bus thread.
	void signal_async_ready();

	private:

	//Connect bus is called only inside of CANBUS obj when the CANBUS::connect_node()node is called.
	void connectBus(CANBus* bus);

	// bus thread only (tick/sync mode: caller's thread). Called by CANBus
	// (a friend) to deliver a frame onto this node's inbox. Private, but
	// still overridable — a derived class may override a private virtual
	// in C++, which is exactly what LoggerNode and several test nodes do.
	//this function is called by the bus to send a frame to this node, and it adds the frame to the receive queue.
	virtual void receive_frame(const CANFrame &frame);

	// bus thread only (tick/sync mode: caller's thread). Called by CANBus
	// (a friend) to have this node process one queued message.
	//process next frame tells the node to process the most important message from its inbox
	//process_frame is overriden for the AgentNode class to accept the message or reject it.
	void process_next_frame();

	//bus-thread callback for async work this node scheduled; the base
	//node has no async work, children (AgentNode) override it.
	virtual void handle_async_completion();

	int id;
	CANBus* bus;
	std::string busName;
    std::string name;

	// bus thread only (tick/sync mode: caller's thread) — pushed by
	// receive_frame(), drained by process_next_frame(). NodeInfo() reads it
	// too, which is why NodeInfo() is offline/tick-mode only.
	//this sorts and stores all of the messages from the bus regardless who sent it
	std::priority_queue<CANFrame> inbox;
};

#endif