SHELL := /bin/sh
ROOT := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
BUILD := $(ROOT)/build

include $(ROOT)/mk/config.mk
include $(ROOT)/mk/tools.mk
include $(ROOT)/mk/modules.mk
include $(ROOT)/mk/apps.mk
include $(ROOT)/mk/services.mk
include $(ROOT)/mk/prebuilt.mk
include $(ROOT)/mk/kernel.mk
include $(ROOT)/mk/image.mk

.PHONY: all tools modules apps services prebuilt kernel image clean help

all: tools modules apps services prebuilt kernel image

help:
	@echo "make tools     - 构建宿主工具"
	@echo "make modules   - 构建 SlyzFS / SlydxFS 模块"
	@echo "make services  - 构建 Ring3 服务镜像"
	@echo "make kernel    - 链接内核"
	@echo "make clean     - 清理 build"
	@echo ""
	@echo "环境变量："
	@echo "  X64_ROOT      x86_64-elf 工具链根目录（或加入 PATH）"
	@echo "  UCRT64_ROOT   Windows 宿主工具运行库（msys2 ucrt64）"
	@echo "  NASM          nasm 可执行文件路径"

clean:
	rm -rf "$(BUILD)"
