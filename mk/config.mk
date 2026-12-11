# 跨平台构建配置：不写死任何用户目录。
# 可通过环境变量覆盖：X64_ROOT、HOST_CC、HOST_CXX、NASM、CC、LD、OBJCOPY。

UNAME_S := $(shell uname -s)
ifeq ($(filter MINGW% MSYS% CYGWIN%,$(UNAME_S)),)
  ifeq ($(UNAME_S),Darwin)
    HOST_OS := darwin
    EXE :=
  else
    HOST_OS := linux
    EXE :=
  endif
else
  HOST_OS := windows
  EXE := .exe
endif

HOST_CC  ?= $(shell command -v gcc 2>/dev/null || command -v cc 2>/dev/null || echo gcc)
HOST_CXX ?= $(shell command -v g++ 2>/dev/null || command -v c++ 2>/dev/null || echo g++)

# Windows 上宿主工具必须与 ucrt64 运行库匹配；优先 UCRT64_ROOT。
ifeq ($(HOST_OS),windows)
  ifneq ($(UCRT64_ROOT),)
    HOST_CC  := $(UCRT64_ROOT)/bin/gcc.exe
    HOST_CXX := $(UCRT64_ROOT)/bin/g++.exe
    export PATH := $(UCRT64_ROOT)/bin:$(PATH)
  endif
endif

# 交叉工具链：优先 PATH，其次 X64_ROOT。
X64_PREFIX ?= x86_64-elf-
X64_ROOT   ?= $(shell dirname $$(dirname $$(command -v $(X64_PREFIX)gcc 2>/dev/null)) 2>/dev/null)
CROSS_CC      ?= $(if $(X64_ROOT),$(X64_ROOT)/bin/$(X64_PREFIX)gcc,$(X64_PREFIX)gcc)
CROSS_OBJCOPY ?= $(if $(X64_ROOT),$(X64_ROOT)/bin/$(X64_PREFIX)objcopy,$(X64_PREFIX)objcopy)
CROSS_NM      ?= $(if $(X64_ROOT),$(X64_ROOT)/bin/$(X64_PREFIX)nm,$(X64_PREFIX)nm)
NASM    ?= $(shell command -v nasm 2>/dev/null || echo nasm)
PYTHON  ?= $(shell command -v python3 2>/dev/null || command -v python 2>/dev/null || echo python)
PE_CC   ?= $(shell command -v x86_64-w64-mingw32-gcc 2>/dev/null || echo $(HOST_CC))

CF_SVC := -ffreestanding -nostdlib -m64 -mcmodel=large -fno-pic -fno-pie \
  -fno-builtin -fno-stack-protector -mno-red-zone -mno-sse -mno-sse2 \
  -mno-mmx -mno-3dnow -fno-exceptions -fno-asynchronous-unwind-tables \
  -fno-unwind-tables -O2 -I$(ROOT)/src/include -I$(ROOT)/src/kernel

ifeq ($(HOST_OS),windows)
HOST_LDLIBS :=
else
HOST_LDLIBS :=
endif

CF_BASE := -ffreestanding -m64 -mabi=ms -nostdlib -nostartfiles -fno-builtin -O0 \
  -I$(ROOT)/src/include -I$(ROOT)/src/include/freestanding \
  -fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables \
  -fno-stack-protector -mno-red-zone \
  -mno-sse -mno-sse2 -mno-mmx -mno-3dnow -mcmodel=small \
  -fno-pic -fno-pie -fcf-protection=none
CF_VBE   := $(CF_BASE) -DSAYLTER_VBE=1
CF_FAST  := $(CF_BASE) -O2 -fno-tree-loop-distribute-patterns
CF_VBEFAST := $(CF_VBE) -O2 -fno-tree-loop-distribute-patterns

check-toolchain:
	@command -v "$(CROSS_CC)" >/dev/null 2>&1 || \
	  { echo "missing cross gcc: $(CROSS_CC)"; echo "set X64_ROOT or add x86_64-elf-gcc to PATH"; exit 1; }
	@command -v "$(CROSS_OBJCOPY)" >/dev/null 2>&1 || \
	  { echo "missing objcopy: $(CROSS_OBJCOPY)"; exit 1; }
	@command -v "$(NASM)" >/dev/null 2>&1 || \
	  { echo "missing nasm: $(NASM)"; exit 1; }
