KOBJS := \
  $(BUILD)/entry64.o $(BUILD)/tty.o $(BUILD)/keyboard.o $(BUILD)/mouse.o \
  $(BUILD)/vbe.o $(BUILD)/shell.o $(BUILD)/font16x32.o $(BUILD)/kernel.o \
  $(BUILD)/reboot.o $(BUILD)/editor.o $(BUILD)/ui.o $(BUILD)/html.o \
  $(BUILD)/image.o $(BUILD)/inflate.o $(BUILD)/png_dec.o $(BUILD)/jpeg_dec.o \
  $(BUILD)/svg_dec.o $(BUILD)/audio.o $(BUILD)/crypto.o $(BUILD)/x509.o \
  $(BUILD)/tls.o $(BUILD)/slys.o $(BUILD)/slyz3_tty.o $(BUILD)/gui_core.o \
  $(BUILD)/gui_dwm.o $(BUILD)/gui_taskbar.o $(BUILD)/gui_dialog.o \
  $(BUILD)/gui.o $(BUILD)/gui_slyz.o $(BUILD)/acpi.o $(BUILD)/apic.o \
  $(BUILD)/smp.o $(BUILD)/ap_tramp.o $(BUILD)/sha256.o $(BUILD)/auth.o \
  $(BUILD)/slyzvm.o $(BUILD)/slyzvm3.o $(BUILD)/slyzui.o $(BUILD)/mem.o \
  $(BUILD)/task.o $(BUILD)/bsod.o $(BUILD)/vm.o $(BUILD)/cpu.o \
  $(BUILD)/process.o $(BUILD)/sysreg.o $(BUILD)/usermode.o \
  $(BUILD)/userdemo_blob.o $(BUILD)/schedspin_blob.o $(BUILD)/schedtalk_blob.o \
  $(BUILD)/slyzd_blob.o $(BUILD)/rcd_blob.o $(BUILD)/sited_blob.o \
  $(BUILD)/pe.o $(BUILD)/peruntime_pe_blob.o $(BUILD)/pehello_blob.o \
  $(BUILD)/faultlab.o $(BUILD)/unicode.o $(BUILD)/ime.o \
  $(BUILD)/ime_pinyin.o $(BUILD)/ime_words.o $(BUILD)/font_cjk.o \
  $(BUILD)/slyertype.o $(BUILD)/sfont.o $(BUILD)/debug.o $(BUILD)/net.o $(BUILD)/netcmds.o \
  $(BUILD)/system_cfg.o $(BUILD)/lang.o $(BUILD)/slyzfs2_bridge.o \
  $(BUILD)/vdisk.o $(BUILD)/js_value.o $(BUILD)/js_lex.o $(BUILD)/js_parse.o \
  $(BUILD)/js_exec.o $(BUILD)/js_builtin.o $(BUILD)/js_builtin2.o \
  $(BUILD)/js_regex.o $(BUILD)/js_dom.o $(BUILD)/acpica_osl.o \
  $(BUILD)/acpica_glue.o $(BUILD)/i2c_tp.o $(BUILD)/gpu.o \
  $(BUILD)/usb_msc.o $(BUILD)/ehci_msc.o $(BUILD)/ahci.o $(BUILD)/nvme.o \
  $(BUILD)/blk.o $(BUILD)/install_marker.o $(BUILD)/install_core.o \
  $(BUILD)/install_text.o $(BUILD)/install_region.o $(BUILD)/gui_install.o \
  $(BUILD)/img_src.o $(BUILD)/slyzfs_ro.o $(BUILD)/sfc.o \
  $(BUILD)/font_embed.o
CF_ACPI := $(CF_BASE) -D__SAYLTEROS__ \
  -I$(ROOT)/third_party/acpica/source/include -O2

ACPI_ROOT := third_party/acpica/source/components
ACPI_SRCS := $(filter-out $(ACPI_ROOT)/%/rsdump.c $(ACPI_ROOT)/rsdump.c, \
  $(patsubst $(ROOT)/%,%, \
    $(wildcard $(ROOT)/$(ACPI_ROOT)/*.c) $(wildcard $(ROOT)/$(ACPI_ROOT)/*/*.c)))
ACPICA_OBJS := $(foreach s,$(ACPI_SRCS),$(BUILD)/acpica/$(subst /,_,$(patsubst $(ACPI_ROOT)/%.c,%.o,$(s))))

define acpi_rule
$(BUILD)/acpica/$(subst /,_,$(patsubst $(ACPI_ROOT)/%.c,%.o,$(1))): $(ROOT)/$(1)
	@mkdir -p $(BUILD)/acpica
	$(CROSS_CC) $(CF_ACPI) -c -o $$@ $$<
endef
$(foreach s,$(ACPI_SRCS),$(eval $(call acpi_rule,$(s))))

$(BUILD)/acpica_osl.o: $(ROOT)/src/kernel/acpica_osl.c
	$(CROSS_CC) $(CF_ACPI) -c -o $@ $<
$(BUILD)/acpica_glue.o: $(ROOT)/src/kernel/acpica_glue.c
	$(CROSS_CC) $(CF_ACPI) -c -o $@ $<
$(BUILD)/i2c_tp.o: $(ROOT)/src/kernel/i2c_tp.c
	$(CROSS_CC) $(CF_ACPI) -c -o $@ $<

CFLAGS := $(CF_BASE)

$(BUILD)/%.o: $(ROOT)/src/kernel/%.c
	$(CROSS_CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/slyzfs2_bridge.o: $(ROOT)/src/fs/slyzfs2_bridge.c
	$(CROSS_CC) $(CF_BASE) -c -o $@ $<

FAST_C := tty ui html image inflate png_dec jpeg_dec audio crypto x509 tls \
  net netcmds slyzvm3 slyz3_tty slyzui gpu usb_msc ehci_msc ahci blk \
  slyertype sfont debug
$(foreach f,$(FAST_C),$(eval $(BUILD)/$(f).o: CFLAGS := $(CF_FAST)))

FP_C := svg_dec mp3 js_value js_lex js_parse js_exec js_builtin js_builtin2 js_regex js_dom
$(foreach f,$(FP_C),$(eval $(BUILD)/$(f).o: CFLAGS := $(CF_FAST) -msse2 -mfpmath=sse -fno-tree-vectorize))

VBE_C := kernel shell gui_core gui_dwm gui_taskbar gui_dialog gui gui_install gui_slyz
$(foreach f,$(VBE_C),$(eval $(BUILD)/$(f).o: CFLAGS := $(CF_VBEFAST)))

$(BUILD)/vbe.o: CFLAGS := $(CF_VBEFAST) -msse2 -mfpmath=sse -fno-tree-loop-distribute-patterns
$(BUILD)/vdisk.o: CFLAGS := $(CF_BASE) -Os
$(BUILD)/editor.o $(BUILD)/sfc.o $(BUILD)/install_core.o \
$(BUILD)/install_text.o $(BUILD)/install_region.o $(BUILD)/install_marker.o: \
  CFLAGS := $(CF_FAST) -Os

$(BUILD)/kernel.elf: $(KOBJS) $(ACPICA_OBJS) $(ROOT)/linker.ld
	$(CROSS_CC) -m64 -mabi=ms -nostdlib -nostartfiles -static -no-pie \
	  -Wl,--build-id=none -Wl,-z,max-page-size=0x1000 \
	  -T $(ROOT)/linker.ld -o $@ $(KOBJS) $(ACPICA_OBJS)

$(BUILD)/kernel.bin: $(BUILD)/kernel.elf
	$(CROSS_OBJCOPY) -O binary $< $@

kernel: $(BUILD)/kernel.bin
