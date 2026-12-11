MODULE_SRC := $(ROOT)/src/fs/slyzfs2.slyz3

$(BUILD)/slyzfs2.asm: $(MODULE_SRC) $(BUILD)/slyz3c$(EXE)
	$(BUILD)/slyz3c$(EXE) compile "$(MODULE_SRC)" -o $@ \
	  --baremetal --entry slyzfs_call --org 0x04000000 --heap 50331648

$(BUILD)/slyzfs2.bin: $(BUILD)/slyzfs2.asm
	$(NASM) -f bin -o $@ $<

$(BUILD)/slyzfs2.slys: $(BUILD)/slyzfs2.bin $(BUILD)/mkslys$(EXE)
	$(BUILD)/mkslys$(EXE) $< $@ slyzfs 0x04000000 0x0 50331648

$(BUILD)/slydxfs.asm: $(MODULE_SRC) $(BUILD)/slyz3c$(EXE)
	$(BUILD)/slyz3c$(EXE) compile "$(MODULE_SRC)" -o $@ \
	  --baremetal --entry slyzfs_call --org 0x07000000 --heap 8388608

$(BUILD)/slydxfs.bin: $(BUILD)/slydxfs.asm
	$(NASM) -f bin -o $@ $<

$(BUILD)/slydxfs.slys: $(BUILD)/slydxfs.bin $(BUILD)/mkslys$(EXE)
	$(BUILD)/mkslys$(EXE) $< $@ slydxfs 0x07000000 0x0 8388608

modules: $(BUILD)/slyzfs2.slys $(BUILD)/slydxfs.slys
