.PHONY: libkumo-force
$(LIBKUMO): libkumo-force
	$(MAKE) -C $(LIBKUMO_DIR) DEVKITPRO="$(DEVKITPRO)"
