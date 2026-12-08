CXX ?= c++
ROOT := ../..
SOURCE := $(ROOT)/sysmodules/messaging/source
BUILD ?= /tmp/horizon-messaging-tests
CPPFLAGS := -I$(ROOT)/libkumo/internal/include -Istubs -I$(SOURCE) -I$(ROOT)/sysmodules/messaging/include -I$(ROOT)/sysmodules/common/include \
 -I$(ROOT)/sysmodules/cloud_metadata/include -I$(ROOT)/libkumo/include \
 -isystem $(ROOT)/vendor/rapidjson/include
CXXFLAGS := -std=c++23 -Wall -Wextra -Werror -Wno-deprecated-declarations
.PHONY: test
test: $(BUILD)/sqs_test $(BUILD)/gcp_test
	$(BUILD)/sqs_test
	$(BUILD)/gcp_test
$(BUILD):
	mkdir -p $@
# Host fixtures replace only the HTTP transport.
$(BUILD)/sqs_test: sqs_test.cpp $(SOURCE)/config.cpp $(SOURCE)/aws_sqs.cpp $(SOURCE)/aws_request.cpp \
    $(SOURCE)/aws_message.cpp $(SOURCE)/gcp_pubsub.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -lcurl -o $@

CRYPTO := $(BUILD)/crypto
CRYPTO_INCLUDES := -I$(ROOT)/vendor/mbedtls/tf-psa-crypto/drivers/builtin/include \
    -I$(ROOT)/vendor/mbedtls/include -I$(ROOT)/vendor/mbedtls/tf-psa-crypto/include \
    -I$(CRYPTO)/tf-psa-crypto/include
CRYPTO_LIBS := $(CRYPTO)/library/libmbedx509.a $(CRYPTO)/tf-psa-crypto/core/libtfpsacrypto.a
PYTHON ?= python3
$(CRYPTO)/library/libmbedx509.a: | $(BUILD)
	cmake -S $(ROOT)/vendor/mbedtls -B $(CRYPTO) -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
	    -DDISABLE_PACKAGE_CONFIG_AND_INSTALL=ON -DPython3_EXECUTABLE=$$(command -v $(PYTHON))
	cmake --build $(CRYPTO) -j4
$(BUILD)/sns_test: sns_test.cpp $(SOURCE)/config.cpp $(SOURCE)/aws_sns.cpp $(SOURCE)/aws_request.cpp \
    $(SOURCE)/aws_message.cpp $(SOURCE)/sns_message.cpp $(SOURCE)/sns_verify.cpp $(SOURCE)/gcp_pubsub.cpp \
    $(CRYPTO)/library/libmbedx509.a
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(CRYPTO_INCLUDES) $(filter %.cpp %.o,$^) $(CRYPTO_LIBS) -lcurl -o $@
test: sns-test
.PHONY: sns-test
sns-test: $(BUILD)/sns_test
	$(PYTHON) sns_fixtures.py $(BUILD)/sns-fixtures
	$(BUILD)/sns_test $(BUILD)/sns-fixtures

CLOUD := $(ROOT)/sysmodules/common/cloud
$(BUILD)/gcp_test: gcp_test.cpp $(SOURCE)/config.cpp $(SOURCE)/credentials.cpp $(SOURCE)/gcp_pubsub.cpp \
    $(CLOUD)/google_auth.cpp $(CLOUD)/google_credentials.cpp $(CLOUD)/google_token.cpp | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ -lcurl -o $@
