.DEFAULT_GOAL := nx_release
.PHONY: nx_release nx_debug nx_audit clean
nx_release:
	$(MAKE) -f Makefile.native VARIANT=release
nx_debug:
	$(MAKE) -f Makefile.native VARIANT=debug
nx_audit:
	$(MAKE) -f Makefile.native VARIANT=audit
clean:
	$(MAKE) -f Makefile.native clean

.PHONY: host-test
host-test:
	@mkdir -p build/host
	$(CXX) -std=c++23 -Wall -Wextra -Werror -fsanitize=address,undefined -isystem ../../vendor/rapidjson/include ../../tests/asset_controller/assets_test.cpp -o build/host/assets-test
	build/host/assets-test
