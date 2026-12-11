$(BUILD)/entry64.o: $(ROOT)/src/boot/entry64.asm
	$(NASM) -f elf64 -o $@ $<
$(BUILD)/usermode.o: $(ROOT)/src/kernel/usermode.asm
	$(NASM) -f elf64 -o $@ $<
$(BUILD)/ap_tramp.o: $(ROOT)/src/boot/ap_tramp.asm
	$(NASM) -f elf64 -o $@ $<

define user_blob
$(BUILD)/$(1).bin: $(ROOT)/src/user/$(1).asm
	$(NASM) -f bin -o $$@ $$<
$(BUILD)/$(1)_blob.o: $(BUILD)/$(1).bin
	cd $(ROOT) && $(CROSS_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section '.data=.rodata,alloc,load,readonly,data,contents' \
	  --redefine-sym _binary_build_$(1)_bin_start=$(1)_blob \
	  --redefine-sym _binary_build_$(1)_bin_end=$(1)_blob_end \
	  build/$(1).bin build/$(1)_blob.o
endef
$(foreach b,userdemo schedspin schedtalk,$(eval $(call user_blob,$(b))))

$(BUILD)/stfont.bin: $(ROOT)/fonts/ubuntu-mono/UbuntuMono-Regular.ttf
	cp $< $@
$(BUILD)/font_embed.o: $(BUILD)/stfont.bin
	cd $(ROOT) && $(CROSS_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section '.data=.rodata,alloc,load,readonly,data,contents' \
	  --redefine-sym _binary_build_stfont_bin_start=slyertype_embedded_ttf \
	  --redefine-sym _binary_build_stfont_bin_end=slyertype_embedded_ttf_end \
	  build/stfont.bin build/font_embed.o

$(BUILD)/peruntime.dll: $(ROOT)/src/user/peruntime.c
	$(PE_CC) -O2 -shared -nostdlib -mno-red-zone -fno-builtin \
	  -fno-stack-protector -fno-asynchronous-unwind-tables -fno-ident \
	  -I$(ROOT)/src/include -Wl,--image-base,0x400001000000 \
	  -Wl,--export-all-symbols -Wl,--entry,pe_shim_start -o $@ $<
$(BUILD)/pehello.exe: $(ROOT)/samples/pe/hello.c
	$(PE_CC) -O2 -o $@ $<

$(BUILD)/peruntime_pe_blob.o: $(BUILD)/peruntime.dll
	cd $(ROOT) && $(CROSS_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section '.data=.rodata,alloc,load,readonly,data,contents' \
	  --redefine-sym _binary_build_peruntime_dll_start=peruntime_pe_blob \
	  --redefine-sym _binary_build_peruntime_dll_end=peruntime_pe_blob_end \
	  build/peruntime.dll build/peruntime_pe_blob.o
$(BUILD)/pehello_blob.o: $(BUILD)/pehello.exe
	cd $(ROOT) && $(CROSS_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section '.data=.rodata,alloc,load,readonly,data,contents' \
	  --redefine-sym _binary_build_pehello_exe_start=pehello_blob \
	  --redefine-sym _binary_build_pehello_exe_end=pehello_blob_end \
	  build/pehello.exe build/pehello_blob.o

prebuilt: $(BUILD)/entry64.o $(BUILD)/usermode.o $(BUILD)/ap_tramp.o \
  $(BUILD)/userdemo_blob.o $(BUILD)/schedspin_blob.o $(BUILD)/schedtalk_blob.o \
  $(BUILD)/font_embed.o $(BUILD)/peruntime_pe_blob.o $(BUILD)/pehello_blob.o
