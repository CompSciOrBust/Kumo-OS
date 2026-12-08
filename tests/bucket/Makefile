CXX ?= c++
ROOT := ../..
CPPFLAGS := -I$(ROOT)/libkumo/internal/include -I$(ROOT)/sysmodules/bucket/include -I$(ROOT)/sysmodules/bucket/source -I$(ROOT)/sysmodules/common/include \
    -I$(ROOT)/sysmodules/cloud_metadata/include -isystem $(ROOT)/vendor/rapidjson/include
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror
BUILD ?= /tmp/horizon-bucket-tests
SOURCE := $(ROOT)/sysmodules/bucket/source
CLOUD := $(ROOT)/sysmodules/common/cloud

.PHONY: all test clean
all: $(BUILD)/protocol_test $(BUILD)/config_test $(BUILD)/gcs_request_test \
    $(BUILD)/gcs_credentials_test $(BUILD)/gcs_token_test $(BUILD)/gcs_metadata_test

test: all
	$(BUILD)/protocol_test
	$(BUILD)/config_test
	$(BUILD)/gcs_request_test
	$(BUILD)/gcs_credentials_test
	$(BUILD)/gcs_token_test
	$(BUILD)/gcs_metadata_test
	$(BUILD)/s3_backend_test

$(BUILD):
	mkdir -p $@

$(BUILD)/protocol_test: protocol_test.cpp $(SOURCE)/protocol.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -o $@

$(BUILD)/config_test: config_test.cpp $(SOURCE)/config.cpp $(SOURCE)/protocol.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -o $@

$(BUILD)/gcs_request_test: gcs_request_test.cpp $(SOURCE)/gcs_request.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -o $@

$(BUILD)/gcs_credentials_test: gcs_credentials_test.cpp $(CLOUD)/google_credentials.cpp \
    $(CLOUD)/google_auth.cpp $(CLOUD)/google_token.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -o $@

$(BUILD)/gcs_token_test: gcs_token_test.cpp $(CLOUD)/google_token.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -o $@

ifeq ($(shell uname -s),Darwin)
GC_SECTIONS := -Wl,-dead_strip
else
GC_SECTIONS := -Wl,--gc-sections
endif

$(BUILD)/gcs_metadata_test: gcs_metadata_test.cpp $(SOURCE)/gcs_backend.cpp \
    $(SOURCE)/gcs_request.cpp $(SOURCE)/protocol.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -ffunction-sections -fdata-sections $^ $(GC_SECTIONS) -o $@

clean:
	rm -rf $(BUILD)

all: $(BUILD)/s3_backend_test

$(BUILD)/s3_backend_test: s3_backend_test.cpp $(SOURCE)/s3_backend.cpp $(SOURCE)/gcs_backend.cpp \
    $(SOURCE)/gcs_presign.cpp $(SOURCE)/gcs_request.cpp $(SOURCE)/protocol.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) -Istubs \
	    -I$(ROOT)/libkumo/include $(CXXFLAGS) -std=c++20 $^ -o $@
