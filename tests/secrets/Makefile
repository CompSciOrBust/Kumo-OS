CXX ?= c++
ROOT := ../..
MODULE := $(ROOT)/sysmodules/secrets
CPPFLAGS := -I$(ROOT)/libkumo/internal/include -I$(MODULE)/include -I$(MODULE)/source -I$(ROOT)/sysmodules/common/include \
    -I$(ROOT)/sysmodules/cloud_metadata/include -isystem $(ROOT)/vendor/rapidjson/include
CXXFLAGS := -std=c++23 -Wall -Wextra -Werror
BUILD ?= /tmp/horizon-secrets-tests

.PHONY: test
test: $(BUILD)/secrets_test
	$(BUILD)/secrets_test

$(BUILD)/secrets_test: secrets_test.cpp $(MODULE)/source/config.cpp $(MODULE)/source/response.cpp
	mkdir -p $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -o $@
