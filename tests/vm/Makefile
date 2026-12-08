CXX ?= c++
ROOT := ../..
SOURCE := $(ROOT)/sysmodules/vm/source
BUILD ?= /tmp/horizon-vm-tests
CPPFLAGS := -Istubs -I$(SOURCE) -I$(ROOT)/libkumo/include -I$(ROOT)/libkumo/internal/include \
    -I$(ROOT)/sysmodules/common/include -isystem $(ROOT)/vendor/rapidjson/include
CXXFLAGS := -std=c++23 -Wall -Wextra -Werror -Wno-missing-field-initializers
OBJECTS := $(BUILD)/provider_test.o $(BUILD)/provider.o

.PHONY: test
test: $(BUILD)/provider_test
	$(BUILD)/provider_test

$(BUILD)/provider_test: $(OBJECTS)
	$(CXX) $^ -o $@

$(BUILD)/provider_test.o: provider_test.cpp
$(BUILD)/provider.o: $(SOURCE)/provider.cpp
$(OBJECTS):
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(OBJECTS:.o=.d)
