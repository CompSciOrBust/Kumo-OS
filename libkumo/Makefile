DEVKITPRO ?= /opt/devkitpro
TOOLCHAIN := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
CXX := $(TOOLCHAIN)g++
AR := $(TOOLCHAIN)ar
BUILD ?= build
LIB := $(BUILD)/libkumo.a
SOURCES := source/bucket/client.cpp source/bucket/ipc.cpp \
    source/messaging/client.cpp source/messaging/api.cpp \
    source/vm/client.cpp source/llm/client.cpp source/llm/helpers.cpp source/provision/client.cpp \
    source/sqlite/client.cpp source/sqlite/api.cpp \
    source/secrets/client.cpp source/secrets/api.cpp \
    source/cloud_metadata/client.cpp source/cloud_metadata/api.cpp source/cloud_metadata/aws_signing.cpp \
    source/api_gateway/client.cpp source/api_gateway/api.cpp \
    source/devtools/client.cpp source/log.cpp
OBJECTS := $(SOURCES:%.cpp=$(BUILD)/%.o)

$(BUILD)/source/llm/helpers.o: CPPFLAGS += -isystem ../vendor/rapidjson/include

CPPFLAGS += -D__SWITCH__ -Iinclude -Iinternal/include -I$(DEVKITPRO)/libnx/include
CXXFLAGS += -std=gnu++23 -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft \
    -O2 -fPIE -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections \
    -Wall -Wextra -Werror -Wno-missing-field-initializers

.PHONY: all
all: $(LIB)

$(LIB): $(OBJECTS) Makefile
	@set -e; temporary="$@.$$$$"; trap 'rm -f "$$temporary"' EXIT; \
	    $(AR) rcs "$$temporary" $(OBJECTS); mv -f "$$temporary" "$@"

$(BUILD)/%.o: %.cpp Makefile
	@mkdir -p $(dir $@)
	@set -e; temporary="$@.$$$$"; trap 'rm -f "$$temporary" "$$temporary.d"' EXIT; \
	    $(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -MT "$@" -MF "$$temporary.d" -c "$<" -o "$$temporary"; \
	    mv -f "$$temporary.d" "$(@:.o=.d)"; mv -f "$$temporary" "$@"

-include $(OBJECTS:.o=.d)
