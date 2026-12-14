CXX ?= c++
ROOT := ../..
SOURCE := $(ROOT)/sysmodules/llm/source
BUILD ?= $(ROOT)/build/llm-tests
CPPFLAGS := -Istubs -I$(SOURCE) -I$(ROOT)/libkumo/include -I$(ROOT)/sysmodules/common/include \
    -isystem $(ROOT)/vendor/rapidjson/include
CXXFLAGS := -std=c++23 -Wall -Wextra -Werror -Wno-missing-field-initializers
OBJECTS := $(BUILD)/inference_test.o $(BUILD)/stream.o $(BUILD)/request.o

.PHONY: test
test: $(BUILD)/inference_test
	$(BUILD)/inference_test

$(BUILD)/inference_test: $(OBJECTS)
	$(CXX) $^ -lz -o $@

$(BUILD)/inference_test.o: inference_test.cpp
$(BUILD)/stream.o: $(SOURCE)/stream.cpp
$(BUILD)/request.o: $(SOURCE)/request.cpp
$(OBJECTS):
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(OBJECTS:.o=.d)

HELPER_OBJECTS := $(BUILD)/helpers_test.o $(BUILD)/helpers.o

test: helpers-test

.PHONY: helpers-test
helpers-test: $(BUILD)/helpers_test
	$(BUILD)/helpers_test

$(BUILD)/helpers_test: $(HELPER_OBJECTS)
	$(CXX) $^ -o $@

$(BUILD)/helpers_test.o: helpers_test.cpp
$(BUILD)/helpers.o: $(ROOT)/libkumo/source/llm/helpers.cpp
$(HELPER_OBJECTS):
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(HELPER_OBJECTS:.o=.d)
