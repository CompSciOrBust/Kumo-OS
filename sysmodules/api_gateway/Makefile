.DEFAULT_GOAL := nx_release

.PHONY: nx_release nx_debug nx_audit host-test clean
nx_release:
	$(MAKE) -f Makefile.native VARIANT=release
nx_debug:
	$(MAKE) -f Makefile.native VARIANT=debug
nx_audit:
	$(MAKE) -f Makefile.native VARIANT=audit
host-test:
	@mkdir -p build/host
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_routes_test.cpp -o build/host/sdk-routes
	build/host/sdk-routes
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_runtime_test.cpp -o build/host/sdk-runtime
	build/host/sdk-runtime
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_parameter_test.cpp -o build/host/sdk-parameter
	build/host/sdk-parameter
	$(CXX) -std=c++23 -Wall -Wextra -Werror -pthread -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_runtime_concurrency_test.cpp -o build/host/sdk-runtime-concurrency
	build/host/sdk-runtime-concurrency
	$(CXX) -std=c++23 -Wall -Wextra -Werror -pthread -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_transport_loss_test.cpp -o build/host/sdk-transport-loss
	build/host/sdk-transport-loss
	$(CXX) -std=c++23 -Wall -Wextra -Werror -pthread -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_shutdown_test.cpp -o build/host/sdk-shutdown
	build/host/sdk-shutdown
	$(CXX) -std=c++23 -Wall -Wextra -Werror -pthread -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_startup_diagnostic_test.cpp -o build/host/sdk-startup-diagnostic
	build/host/sdk-startup-diagnostic
	$(CXX) -std=c++23 -Wall -Wextra -Werror -pthread -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_websocket_concurrency_test.cpp -o build/host/sdk-websocket-concurrency
	build/host/sdk-websocket-concurrency
	$(CXX) -std=c++23 -Wall -Wextra -Werror -pthread -I../../tests/api_gateway/stubs -I../../libkumo/include \
		../../tests/api_gateway/sdk_websocket_retry_test.cpp -o build/host/sdk-websocket-retry
	build/host/sdk-websocket-retry
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -isystem ../../vendor/rapidjson/include \
		-fsanitize=address,undefined ../../tests/api_gateway/config_test.cpp source/config/config.cpp \
		source/http/http.cpp -o build/host/config
	build/host/config
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined \
		../../tests/api_gateway/http_routing_test.cpp source/http/http.cpp source/routing/routing.cpp -o build/host/http-routing
	build/host/http-routing
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined -pthread \
		../../tests/api_gateway/mailbox_test.cpp source/dispatch/mailbox.cpp source/http/http.cpp \
		source/routing/routing.cpp source/websocket/websocket.cpp -o build/host/mailbox
	build/host/mailbox
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined -pthread \
		../../tests/api_gateway/request_stream_test.cpp source/dispatch/mailbox.cpp source/http/http.cpp \
		source/routing/routing.cpp source/websocket/websocket.cpp -o build/host/request-stream
	build/host/request-stream
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined -pthread \
		../../tests/api_gateway/websocket_claim_test.cpp source/dispatch/mailbox.cpp source/http/http.cpp \
		source/routing/routing.cpp source/websocket/websocket.cpp -o build/host/websocket-claim
	build/host/websocket-claim
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined -pthread \
		../../tests/api_gateway/headers_test.cpp source/dispatch/mailbox.cpp source/http/http.cpp \
		source/routing/routing.cpp source/websocket/websocket.cpp -o build/host/headers
	build/host/headers
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined -pthread \
		../../tests/api_gateway/mailbox_limits_test.cpp source/dispatch/mailbox.cpp source/http/http.cpp \
		source/routing/routing.cpp source/websocket/websocket.cpp -o build/host/mailbox-limits
	build/host/mailbox-limits
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined -pthread \
		../../tests/api_gateway/cancellation_credit_test.cpp source/dispatch/mailbox.cpp source/http/http.cpp \
		source/routing/routing.cpp source/websocket/websocket.cpp -o build/host/cancellation-credit
	build/host/cancellation-credit
	$(CXX) -std=c++23 -Wall -Wextra -Werror -I../../libkumo/include -fsanitize=address,undefined -pthread \
		../../tests/api_gateway/worker_capacity_test.cpp source/dispatch/mailbox.cpp source/http/http.cpp \
		source/routing/routing.cpp source/websocket/websocket.cpp -o build/host/worker-capacity
	build/host/worker-capacity
clean:
	$(MAKE) -f Makefile.native VARIANT=release clean
	$(MAKE) -f Makefile.native VARIANT=debug clean
	$(MAKE) -f Makefile.native VARIANT=audit clean
