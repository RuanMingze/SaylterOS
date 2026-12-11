TOOLS := \
  $(BUILD)/mkfs2$(EXE) \
  $(BUILD)/mkslys$(EXE) \
  $(BUILD)/mkiso$(EXE) \
  $(BUILD)/slyz3c$(EXE)

$(BUILD):
	mkdir -p "$(BUILD)"

$(BUILD)/mkfs2$(EXE): $(ROOT)/tools/mkfs2/mkfs2.cpp | $(BUILD)
	$(HOST_CXX) -std=c++17 -O2 -I$(ROOT)/src/include -o $@ $<

$(BUILD)/mkslys$(EXE): $(ROOT)/tools/mkslys/mkslys.cpp | $(BUILD)
	$(HOST_CXX) -std=c++17 -O2 -o $@ $<

$(BUILD)/mkiso$(EXE): $(ROOT)/tools/mkiso/mkiso.cpp | $(BUILD)
	$(HOST_CXX) -std=c++17 -O2 -o $@ $<

$(BUILD)/slyz3c$(EXE): $(ROOT)/tools/slyz3c/slyz3c.c | $(BUILD)
	$(HOST_CC) -O2 -I$(ROOT)/src/include -o $@ $<

tools: $(TOOLS)
