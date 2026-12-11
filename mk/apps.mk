$(BUILD)/apps:
	mkdir -p "$(BUILD)/apps"

$(BUILD)/apps/webdav.slyz: $(ROOT)/samples/webdav3.slyz3 $(BUILD)/slyz3c$(EXE) | $(BUILD)/apps
	$(BUILD)/slyz3c$(EXE) compile $< -o $@

apps: $(BUILD)/apps/webdav.slyz
