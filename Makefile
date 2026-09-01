CXX = g++
CXXFLAGS = -std=c++17 -Wall -Wextra -pedantic -Iinclude -pthread
DEPFLAGS = -MMD -MP
LDLIBS = -lcurl

TARGET = orchestration
STRESS_TARGET = stress_test

SRC_DIR = src
INC_DIR = include
BUILD_DIR = build
TESTS_DIR = tests

# Sources
SOURCES = $(SRC_DIR)/main.cpp \
          $(SRC_DIR)/CANNode.cpp \
          $(SRC_DIR)/CANBus.cpp \
          $(SRC_DIR)/AgentNode.cpp \
          $(SRC_DIR)/LoggerNode.cpp \
          $(SRC_DIR)/LLMClient.cpp \
          $(SRC_DIR)/LLMConfig.cpp \
          $(SRC_DIR)/ThreadPool.cpp

STRESS_SOURCES = $(TESTS_DIR)/stress_test.cpp \
                 $(SRC_DIR)/CANNode.cpp \
                 $(SRC_DIR)/CANBus.cpp \
                 $(SRC_DIR)/AgentNode.cpp \
                 $(SRC_DIR)/LoggerNode.cpp \
                 $(SRC_DIR)/LLMClient.cpp \
                 $(SRC_DIR)/LLMConfig.cpp \
                 $(SRC_DIR)/ThreadPool.cpp

CONFIG_TEST_TARGET = llm_config_test
CONFIG_TEST_SOURCES = $(TESTS_DIR)/llm_config_test.cpp \
                      $(SRC_DIR)/LLMConfig.cpp
CONFIG_TEST_OBJECTS = $(BUILD_DIR)/llm_config_test.o $(BUILD_DIR)/LLMConfig.o

CLIENT_TEST_TARGET = llm_client_test
CLIENT_TEST_OBJECTS = $(BUILD_DIR)/llm_client_test.o $(BUILD_DIR)/LLMClient.o

TASK_LOOP_TEST_TARGET = task_loop_test
TASK_LOOP_TEST_OBJECTS = $(BUILD_DIR)/task_loop_test.o $(BUILD_DIR)/AgentNode.o \
                         $(BUILD_DIR)/CANNode.o $(BUILD_DIR)/CANBus.o \
                         $(BUILD_DIR)/LLMClient.o $(BUILD_DIR)/ThreadPool.o

BUS_THREAD_TEST_TARGET = bus_thread_test
BUS_THREAD_TEST_OBJECTS = $(BUILD_DIR)/bus_thread_test.o $(BUILD_DIR)/CANNode.o \
                          $(BUILD_DIR)/CANBus.o

THREAD_POOL_TEST_TARGET = thread_pool_test
THREAD_POOL_TEST_OBJECTS = $(BUILD_DIR)/thread_pool_test.o $(BUILD_DIR)/ThreadPool.o

ASYNC_AGENT_TEST_TARGET = async_agent_test
ASYNC_AGENT_TEST_OBJECTS = $(BUILD_DIR)/async_agent_test.o $(BUILD_DIR)/AgentNode.o \
                           $(BUILD_DIR)/CANNode.o $(BUILD_DIR)/CANBus.o \
                           $(BUILD_DIR)/LLMClient.o $(BUILD_DIR)/ThreadPool.o

TSAN_ASYNC_TARGET = async_agent_test_tsan
TSAN_BUS_TARGET = bus_thread_test_tsan
TSAN_POOL_TARGET = thread_pool_test_tsan

# Objects
OBJECTS = $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(SOURCES))
STRESS_OBJECTS = $(patsubst $(TESTS_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(filter $(TESTS_DIR)/%.cpp,$(STRESS_SOURCES))) \
                 $(patsubst $(SRC_DIR)/%.cpp,$(BUILD_DIR)/%.o,$(filter $(SRC_DIR)/%.cpp,$(STRESS_SOURCES)))

# Compiler-generated header dependency files. These ensure that changing a
# header rebuilds every object file that includes it.
DEPS = $(sort $(OBJECTS:.o=.d) $(STRESS_OBJECTS:.o=.d) $(CONFIG_TEST_OBJECTS:.o=.d) $(CLIENT_TEST_OBJECTS:.o=.d) $(TASK_LOOP_TEST_OBJECTS:.o=.d) $(BUS_THREAD_TEST_OBJECTS:.o=.d) $(THREAD_POOL_TEST_OBJECTS:.o=.d) $(ASYNC_AGENT_TEST_OBJECTS:.o=.d))

.PHONY: all directories clean run run_stress test tsan

all: directories $(TARGET) $(STRESS_TARGET) $(CONFIG_TEST_TARGET) $(CLIENT_TEST_TARGET) $(TASK_LOOP_TEST_TARGET) $(BUS_THREAD_TEST_TARGET) $(THREAD_POOL_TEST_TARGET) $(ASYNC_AGENT_TEST_TARGET)

directories:
	@mkdir -p $(BUILD_DIR) logs

$(TARGET): $(OBJECTS)
	$(CXX) $(CXXFLAGS) $(OBJECTS) -o $(TARGET) $(LDLIBS)

$(STRESS_TARGET): directories $(STRESS_OBJECTS)
	$(CXX) $(CXXFLAGS) $(STRESS_OBJECTS) -o $(STRESS_TARGET) $(LDLIBS)

$(CONFIG_TEST_TARGET): directories $(CONFIG_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) $(CONFIG_TEST_OBJECTS) -o $(CONFIG_TEST_TARGET) $(LDLIBS)

$(CLIENT_TEST_TARGET): directories $(CLIENT_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) $(CLIENT_TEST_OBJECTS) -o $(CLIENT_TEST_TARGET) $(LDLIBS)

$(TASK_LOOP_TEST_TARGET): directories $(TASK_LOOP_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) $(TASK_LOOP_TEST_OBJECTS) -o $(TASK_LOOP_TEST_TARGET) $(LDLIBS)

$(BUS_THREAD_TEST_TARGET): directories $(BUS_THREAD_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) $(BUS_THREAD_TEST_OBJECTS) -o $(BUS_THREAD_TEST_TARGET) $(LDLIBS)

$(THREAD_POOL_TEST_TARGET): directories $(THREAD_POOL_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) $(THREAD_POOL_TEST_OBJECTS) -o $(THREAD_POOL_TEST_TARGET) $(LDLIBS)

$(ASYNC_AGENT_TEST_TARGET): directories $(ASYNC_AGENT_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) $(ASYNC_AGENT_TEST_OBJECTS) -o $(ASYNC_AGENT_TEST_TARGET) $(LDLIBS)

$(TSAN_ASYNC_TARGET): directories
	$(CXX) $(CXXFLAGS) -fsanitize=thread -g \
	  $(TESTS_DIR)/async_agent_test.cpp $(SRC_DIR)/AgentNode.cpp \
	  $(SRC_DIR)/CANNode.cpp $(SRC_DIR)/CANBus.cpp \
	  $(SRC_DIR)/LLMClient.cpp $(SRC_DIR)/ThreadPool.cpp \
	  -o $(TSAN_ASYNC_TARGET) $(LDLIBS)

$(TSAN_BUS_TARGET): directories
	$(CXX) $(CXXFLAGS) -fsanitize=thread -g \
	  $(TESTS_DIR)/bus_thread_test.cpp \
	  $(SRC_DIR)/CANNode.cpp $(SRC_DIR)/CANBus.cpp \
	  -o $(TSAN_BUS_TARGET) $(LDLIBS)

$(TSAN_POOL_TARGET): directories
	$(CXX) $(CXXFLAGS) -fsanitize=thread -g \
	  $(TESTS_DIR)/thread_pool_test.cpp $(SRC_DIR)/ThreadPool.cpp \
	  -o $(TSAN_POOL_TARGET) $(LDLIBS)

tsan: $(TSAN_BUS_TARGET) $(TSAN_POOL_TARGET) $(TSAN_ASYNC_TARGET)
	./$(TSAN_BUS_TARGET) && ./$(TSAN_POOL_TARGET) && ./$(TSAN_ASYNC_TARGET)

test: $(CONFIG_TEST_TARGET) $(CLIENT_TEST_TARGET) $(TASK_LOOP_TEST_TARGET) $(BUS_THREAD_TEST_TARGET) $(THREAD_POOL_TEST_TARGET) $(ASYNC_AGENT_TEST_TARGET)
	./$(CONFIG_TEST_TARGET) && ./$(CLIENT_TEST_TARGET) && ./$(TASK_LOOP_TEST_TARGET) && ./$(BUS_THREAD_TEST_TARGET) && ./$(THREAD_POOL_TEST_TARGET) && ./$(ASYNC_AGENT_TEST_TARGET)

# Compile src/ files
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.cpp | directories
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile tests/ files
$(BUILD_DIR)/%.o: $(TESTS_DIR)/%.cpp | directories
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

clean:
	rm -f $(BUILD_DIR)/*.o $(BUILD_DIR)/*.d $(BUILD_DIR)/*.csv \
	      $(BUILD_DIR)/orchestration $(BUILD_DIR)/stress_test \
	      $(TARGET) $(STRESS_TARGET) $(CONFIG_TEST_TARGET) $(CLIENT_TEST_TARGET) \
	      $(TASK_LOOP_TEST_TARGET) $(BUS_THREAD_TEST_TARGET) $(THREAD_POOL_TEST_TARGET) \
	      $(ASYNC_AGENT_TEST_TARGET) \
	      $(TSAN_ASYNC_TARGET) $(TSAN_BUS_TARGET) $(TSAN_POOL_TARGET)

run: $(TARGET)
	./$(TARGET)

run_stress: $(STRESS_TARGET)
	./$(STRESS_TARGET) > /dev/null

-include $(DEPS)
