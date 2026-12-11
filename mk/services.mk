SVC_LD := $(ROOT)/src/user
SVC_OBJ := $(BUILD)/svc

$(SVC_OBJ):
	mkdir -p "$(SVC_OBJ)"

define svc_compile
	$(CROSS_CC) $(CF_SVC) -c -o $(SVC_OBJ)/$(1).o $(2)
endef

$(SVC_OBJ)/slyzd_main.o: $(ROOT)/src/user/slyzd.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -c -o $@ $<
$(SVC_OBJ)/slyzvm3_user.o: $(ROOT)/src/kernel/slyzvm3.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -c -o $@ $<

$(SVC_OBJ)/rcd_main.o: $(ROOT)/src/user/rcd.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -c -o $@ $<
$(SVC_OBJ)/remote_tls.o: $(ROOT)/src/user/remote_tls.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -c -o $@ $<
$(SVC_OBJ)/rcd_screen.o: $(ROOT)/src/user/rcd_screen.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -c -o $@ $<
$(SVC_OBJ)/crypto.o: $(ROOT)/src/kernel/crypto.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -c -o $@ $<

$(SVC_OBJ)/sited_main.o: $(ROOT)/src/user/sited.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -Os -ffunction-sections -fdata-sections \
	  -DSITE_TLS_CERT -DSITE_TLS_X25519_ONLY -c -o $@ $<
$(SVC_OBJ)/site_pem.o: $(ROOT)/src/user/site_pem.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -Os -ffunction-sections -fdata-sections \
	  -DSITE_TLS_CERT -DSITE_TLS_X25519_ONLY -c -o $@ $<
$(SVC_OBJ)/sited_tls.o: $(ROOT)/src/user/remote_tls.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -Os -ffunction-sections -fdata-sections \
	  -DSITE_TLS_CERT -DSITE_TLS_X25519_ONLY -c -o $@ $<
$(SVC_OBJ)/sited_crypto.o: $(ROOT)/src/kernel/crypto.c | $(SVC_OBJ)
	$(CROSS_CC) $(CF_SVC) -Os -ffunction-sections -fdata-sections \
	  -DSITE_TLS_CERT -DSITE_TLS_X25519_ONLY -c -o $@ $<

$(BUILD)/slyzd.elf: $(SVC_OBJ)/slyzd_main.o $(SVC_OBJ)/slyzvm3_user.o
	$(CROSS_CC) -nostdlib -m64 -no-pie -Wl,--build-id=none \
	  -T $(SVC_LD)/slyzd.ld -o $@ $^

$(BUILD)/rcd.elf: $(SVC_OBJ)/rcd_main.o $(SVC_OBJ)/remote_tls.o \
                  $(SVC_OBJ)/rcd_screen.o $(SVC_OBJ)/crypto.o
	$(CROSS_CC) -nostdlib -m64 -no-pie -Wl,--build-id=none \
	  -T $(SVC_LD)/rcd.ld -o $@ $^

$(BUILD)/sited.elf: $(SVC_OBJ)/sited_main.o $(SVC_OBJ)/site_pem.o \
                    $(SVC_OBJ)/sited_tls.o $(SVC_OBJ)/sited_crypto.o
	$(CROSS_CC) -nostdlib -m64 -no-pie -Wl,--build-id=none -Wl,--gc-sections \
	  -T $(SVC_LD)/sited.ld -o $@ $^

$(BUILD)/slyzd.raw.bin: $(BUILD)/slyzd.elf
	$(CROSS_OBJCOPY) -O binary $< $@
$(BUILD)/rcd.raw.bin: $(BUILD)/rcd.elf
	$(CROSS_OBJCOPY) -O binary $< $@
$(BUILD)/sited.raw.bin: $(BUILD)/sited.elf
	$(CROSS_OBJCOPY) -O binary $< $@

define svc_pack
	@e=`$(CROSS_NM) $(1).elf | awk '$$3=="_start"{print "0x"$$1}'`; \
	 b=`$(CROSS_NM) $(1).elf | awk '$$3=="__bss_end"{print "0x"$$1}'`; \
	 s=`$(CROSS_NM) $(1).elf | awk '$$3=="__bss_start"{print "0x"$$1}'`; \
	 bss=`$(PYTHON) -c "print(int('$$b',0)-int('$$s',0))"`; \
	 $(PYTHON) $(ROOT)/tools/mksvc.py $(1).raw.bin $(1).bin 0x400000000000 $$e $$bss
endef

$(BUILD)/slyzd.bin: $(BUILD)/slyzd.raw.bin $(BUILD)/slyzd.elf
	$(call svc_pack,$(BUILD)/slyzd)
$(BUILD)/rcd.bin: $(BUILD)/rcd.raw.bin $(BUILD)/rcd.elf
	$(call svc_pack,$(BUILD)/rcd)
$(BUILD)/sited.bin: $(BUILD)/sited.raw.bin $(BUILD)/sited.elf
	$(call svc_pack,$(BUILD)/sited)

define svc_embed
	cd $(ROOT) && $(CROSS_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section '.data=.rodata,alloc,load,readonly,data,contents' \
	  --redefine-sym _binary_build_$(1)_bin_start=$(1)_blob \
	  --redefine-sym _binary_build_$(1)_bin_end=$(1)_blob_end \
	  build/$(1).bin build/$(1)_blob.o
endef

$(BUILD)/slyzd_blob.o: $(BUILD)/slyzd.bin
	$(call svc_embed,slyzd)
$(BUILD)/rcd_blob.o: $(BUILD)/rcd.bin
	$(call svc_embed,rcd)
$(BUILD)/sited_blob.o: $(BUILD)/sited.bin
	$(call svc_embed,sited)

services: $(BUILD)/slyzd_blob.o $(BUILD)/rcd_blob.o $(BUILD)/sited_blob.o
