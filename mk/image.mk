KERNEL_SECTORS = $(shell wc -c < "$(BUILD)/kernel.bin" | awk '{print int(($$1+511)/512)}')

$(BUILD)/boot.bin: $(ROOT)/src/boot/boot.asm
	$(NASM) -f bin -o $@ $<
$(BUILD)/stage2.bin: $(ROOT)/src/boot/stage2.asm
	$(NASM) -f bin -o $@ $<
$(BUILD)/pm.bin: $(ROOT)/src/boot/pm.asm $(BUILD)/kernel.bin
	$(NASM) -f bin -DKERNEL_SECTORS=$(KERNEL_SECTORS) -o $@ $<

PRELOAD := \
  build/apps/webdav.slyz=C:\\system\\apps\\webdav.slyz3 \
  build/slydxfs.slys=C:\\system\\apps\\slydxfs.slys \
  build/slyzfs2.slys=C:\\system\\apps\\slyzfs2.slys \
  assets/fonts/UbuntuMono-Smooth.sfont=C:\\system\\fonts\\UbuntuMono-Smooth.sfont

$(BUILD)/saylter-make.img: $(BUILD)/boot.bin $(BUILD)/stage2.bin $(BUILD)/pm.bin \
  $(BUILD)/kernel.bin $(BUILD)/slyzfs2.slys $(BUILD)/slyzfs2.bin \
  $(BUILD)/mkfs2$(EXE) $(BUILD)/slydxfs.slys $(BUILD)/apps/webdav.slyz \
  $(ROOT)/assets/fonts/UbuntuMono-Smooth.sfont
	cd $(ROOT) && $(PYTHON) tools/mkimage.py build/saylter-make.img \
	  build/boot.bin build/stage2.bin build/pm.bin build/kernel.bin \
	  build/slyzfs2.slys build/slyzfs2.bin build/mkfs2$(EXE) $(PRELOAD)

image: $(BUILD)/saylter-make.img
