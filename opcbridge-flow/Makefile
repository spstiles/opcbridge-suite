CXX = g++
CXXFLAGS = -std=c++17 -Wall -Wextra -O2 -pthread -I../opcbridge
LDFLAGS = -lcurl -lmosquitto -lcrypto -pthread

TARGET = opcbridge-flow
SRCS = opcbridge_flow.cpp

SUITE_VERSION := $(shell (cat ../VERSION 2>/dev/null || echo dev) | tr -d '\r\n')
COMPONENT_VERSION := $(shell (cat VERSION 2>/dev/null || echo dev) | tr -d '\r\n')

all: $(TARGET)

$(TARGET): $(SRCS) flow_save_store.h VERSION ../VERSION ../opcbridge/consumer_demand_client.h ../opcbridge/execution_demand.h ../opcbridge/redundancy_io_authority_file.h ../opcbridge/redundancy_io_authority.h ../opcbridge/control_execution_gate.h ../opcbridge/control_feature_scope.h ../redundancy/control_scope.h ../redundancy/control_config.h ../redundancy/control_runtime_protocol.h ../redundancy/native_common.h ../redundancy/workspace_plan.h
	$(CXX) $(CXXFLAGS) -DOPCBRIDGE_SUITE_VERSION=\"$(SUITE_VERSION)\" -DOPCBRIDGE_FLOW_VERSION=\"$(COMPONENT_VERSION)\" -o $(TARGET) $(SRCS) $(LDFLAGS)

clean:
	rm -f $(TARGET)
