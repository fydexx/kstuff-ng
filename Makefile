PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk

include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

CFLAGS += -Wall -Werror -Os -g0 -ffunction-sections -fdata-sections -fno-stack-protector
# Emit header/.inc dependencies so edits to included files rebuild their
# consumers. Without this, editing e.g. src/fpkg/fpkg_profiles.inc silently
# leaves a stale object linked into kstuff.elf.
CFLAGS += -MMD -MP
FPKG_FW_14_PLUS ?= 0
FPKG_RESUME_TIMEOUT_US ?= 60000000
KSTUFF_OBS ?= 0
CPPFLAGS += -Iinclude -Isrc/core -Isrc/gdb_stub -Isrc/uelf -Isrc/ldr -Isrc/fpkg -DPS5KEK -DKSTUFF_OBS=$(KSTUFF_OBS) -DFPKG_ENABLE_FW_14_PLUS=$(FPKG_FW_14_PLUS) -DFPKG_RESUME_TIMEOUT_US=$(FPKG_RESUME_TIMEOUT_US)

ifneq ($(filter $(KSTUFF_OBS),0 1),$(KSTUFF_OBS))
$(error KSTUFF_OBS must be 0 or 1)
endif
ifneq ($(filter $(FPKG_FW_14_PLUS),0 1),$(FPKG_FW_14_PLUS))
$(error FPKG_FW_14_PLUS must be 0 or 1)
endif

BUILD_CONFIG := .build-config

.PHONY: FORCE
FORCE:

$(BUILD_CONFIG): FORCE
	@tmp="$@.tmp"; \
	printf 'KSTUFF_OBS=%s\nFPKG_FW_14_PLUS=%s\nFPKG_RESUME_TIMEOUT_US=%s\nCFLAGS=%s\nCPPFLAGS=%s\nUELF_OPT=%s\nUELF_ARCH=%s\n' \
		"$(KSTUFF_OBS)" "$(FPKG_FW_14_PLUS)" "$(FPKG_RESUME_TIMEOUT_US)" "$(CFLAGS)" "$(CPPFLAGS)" "$(UELF_OPT)" "$(UELF_ARCH)" > "$$tmp"; \
	if test -f "$@" && cmp -s "$$tmp" "$@"; then rm -f "$$tmp"; else mv "$$tmp" "$@"; fi
 
SRC := $(shell find src -name '*.c' -not -path 'src/uelf/*' -not -name 'dbg_impl.c')

OBJS := $(SRC:.c=.o)
OBJS += src/core/end_shim.o

FREESTANDING := src/r0run.o src/core/shellcore_hooks/fpkg_mount_blob.o src/core/shellcore_hooks/fpkg_resume_blob.o

FPKG_BUILD := build/fpkg
FPKG_MSGBUF_IMAGES := $(FPKG_BUILD)/fpkg_bootstrap_worker.bin
FPKG_EMBED_OBJ := $(FPKG_BUILD)/fpkg_msgbuf_embed.o

YASM   ?= yasm
NASM   ?= nasm
HOSTCC ?= gcc
HOSTAR    ?= ar
HOSTSTRIP ?= strip

HOSTOBJCOPY ?= objcopy

FPKG_A53_CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
FPKG_A53_LD := $(PS5_PAYLOAD_SDK)/bin/clang
FPKG_A53_OBJCOPY := $(PS5_PAYLOAD_SDK)/bin/llvm-objcopy

UELF_OPT   ?= -O3
UELF_ARCH  ?= -march=znver2 -mtune=znver2

LDLIBS := -lkernel \
          -lSceSystemService \
          -lSceUserService \
          -lSceAppInstUtil \
          -lSceFsInternalForVsh \
          -lsqlite3

all: kstuff.elf

kstuff.elf: $(OBJS) $(FREESTANDING) $(FPKG_EMBED_OBJ) Makefile
	$(CC) -o $@ $(OBJS) $(FREESTANDING) $(FPKG_EMBED_OBJ) $(LDLIBS) -Wl,-s -Wl,--gc-sections -Wl,-z,nostart-stop-gc

%.o: %.c $(BUILD_CONFIG)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

CORE_CFLAGS := $(CFLAGS) -O0 -fno-stack-protector -ffunction-sections -fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables
src/core/%.o: src/core/%.c $(BUILD_CONFIG)
	$(CC) $(CPPFLAGS) $(CORE_CFLAGS) -Wno-unused-function -Wno-unused-variable -Wno-parentheses -Wno-format -Wno-string-plus-int -c -o $@ $<
src/gdb_stub/%.o: src/gdb_stub/%.c $(BUILD_CONFIG)
	$(CC) $(CPPFLAGS) $(CORE_CFLAGS) -Wno-unused-function -Wno-unused-variable -Wno-parentheses -Wno-format -Wno-string-plus-int -Wno-pointer-sign -c -o $@ $<

src/structs.inc: src/structs-ps5.inc
	cp $< $@

src/kelf.o: src/kelf.asm src/structs.inc
	$(YASM) -f elf64 $< -o $@

src/kelf: src/kelf.o
	$(HOSTCC) -nostdlib -shared $< -o $@.unstripped
	$(HOSTOBJCOPY) --strip-all $@.unstripped $@
	rm -f $@.unstripped

src/blob_embed.o: src/blob_embed.c src/kelf src/uelf/uelf.bin $(BUILD_CONFIG)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

src/r0run.o: src/r0run.asm
	$(YASM) -f elf64 -o $@ $<

src/core/shellcore_hooks/fpkg_mount.bin: src/core/shellcore_hooks/fpkg_mount.asm $(BUILD_CONFIG)
	$(YASM) -DKSTUFF_OBS=$(KSTUFF_OBS) -f bin $< -o $@
	@test $$(wc -c < $@) -le $$((0x4000)) || (echo "fpkg_mount.bin exceeds the ShellCore wrapper mapping"; rm -f $@; false)

src/core/shellcore_hooks/fpkg_mount_blob.o: src/core/shellcore_hooks/fpkg_mount_blob.asm src/core/shellcore_hooks/fpkg_mount.bin
	$(YASM) -f elf64 $< -o $@
	
src/core/shellcore_hooks/fpkg_resume.bin: src/core/shellcore_hooks/fpkg_resume.asm $(BUILD_CONFIG)
	$(YASM) -DFPKG_RESUME_TIMEOUT_US=$(FPKG_RESUME_TIMEOUT_US) -f bin $< -o $@
	@test $$(wc -c < $@) -le $$((0x4000)) || (echo "fpkg_resume.bin exceeds the ShellCore wrapper mapping"; rm -f $@; false)

src/core/shellcore_hooks/fpkg_resume_blob.o: src/core/shellcore_hooks/fpkg_resume_blob.asm src/core/shellcore_hooks/fpkg_resume.bin
	$(YASM) -f elf64 $< -o $@

$(FPKG_BUILD):
	mkdir -p $@

$(FPKG_EMBED_OBJ): src/fpkg/fpkg_msgbuf_embed.S src/fpkg/fpkg_msgbuf_embed.inc $(FPKG_MSGBUF_IMAGES) $(BUILD_CONFIG) | $(FPKG_BUILD)
	$(CC) $(CPPFLAGS) -DFPKG_WORKER_OUT=$(FPKG_BUILD) -c $< -o $@

$(FPKG_BUILD)/fpkg_bootstrap_worker.bin: src/fpkg/fpkg_bootstrap_worker.S src/fpkg/fpkg_bootstrap_layout.h | $(FPKG_BUILD)
	$(FPKG_A53_CC) --target=aarch64-none-elf -Isrc/fpkg -x assembler-with-cpp -c $< -o $(FPKG_BUILD)/fpkg_bootstrap_worker.o
	$(FPKG_A53_LD) --target=aarch64-none-elf -Wl,-e,fpkg_write_blob_start -Wl,-Ttext,0 -nostdlib -o $(FPKG_BUILD)/fpkg_bootstrap_worker.elf $(FPKG_BUILD)/fpkg_bootstrap_worker.o
	$(FPKG_A53_OBJCOPY) -O binary --only-section=.text $(FPKG_BUILD)/fpkg_bootstrap_worker.elf $@
	@test $$(wc -c < $@) -eq 912

# ---------------------------------------------------------------------------
# External modules (auto-download if missing)
# ---------------------------------------------------------------------------
MODULE   := module
BEARSSL  := $(MODULE)/BearSSL
ISA_L    := $(MODULE)/isa-l_crypto
BSD_HDRS := $(PS5_PAYLOAD_SDK)/target/include

GIT        ?= git

# Upstream URLs used when git submodule is not registered
BEARSSL_URL ?= https://www.bearssl.org/git/BearSSL
ISAL_URL    ?= https://github.com/intel/isa-l_crypto.git

BEARSSL_SENTINEL := $(BEARSSL)/src/ssl/ssl_engine.c
ISAL_SENTINEL    := $(ISA_L)/include/isa-l_crypto/aes_xts.h

.PHONY: modules
modules:
	@mkdir -p $(MODULE)
	@rc=0; \
	if [ ! -f "$(BEARSSL_SENTINEL)" ]; then \
	  if [ -e "$(BEARSSL)" ] && { [ ! -d "$(BEARSSL)" ] || [ -n "$$(ls -A "$(BEARSSL)" 2>/dev/null)" ]; }; then \
	    echo "  module: ERROR -- $(BEARSSL) exists and is not empty; refusing to overwrite local files."; \
	    rc=1; \
	  else \
	    echo "  module: $(BEARSSL) not populated, trying submodule..."; \
	    if ! $(GIT) submodule update --init --recursive --depth 1 "$(BEARSSL)" 2>/dev/null; then \
	      echo "  module: submodule failed / not registered, cloning $(BEARSSL_URL)..."; \
	      tmp="$(BEARSSL).tmp.$$$$"; \
	      rm -rf "$$tmp"; \
	      if $(GIT) clone --depth 1 "$(BEARSSL_URL)" "$$tmp" && [ -f "$$tmp/src/ssl/ssl_engine.c" ]; then \
	        if [ -d "$(BEARSSL)" ]; then rmdir "$(BEARSSL)" || rc=1; fi; \
	        if [ "$$rc" -eq 0 ]; then mv "$$tmp" "$(BEARSSL)" || rc=1; fi; \
	      else \
	        rc=1; \
	      fi; \
	      rm -rf "$$tmp"; \
	    fi; \
	    if [ ! -f "$(BEARSSL_SENTINEL)" ]; then \
	      echo "  module: ERROR -- $(BEARSSL) still not populated."; \
	      echo "  module:   check network access or set BEARSSL_URL="; \
	      rc=1; \
	    fi; \
	  fi; \
	fi; \
	if [ ! -f "$(ISAL_SENTINEL)" ]; then \
	  if [ -e "$(ISA_L)" ] && { [ ! -d "$(ISA_L)" ] || [ -n "$$(ls -A "$(ISA_L)" 2>/dev/null)" ]; }; then \
	    echo "  module: ERROR -- $(ISA_L) exists and is not empty; refusing to overwrite local files."; \
	    rc=1; \
	  else \
	    echo "  module: $(ISA_L) not populated, trying submodule..."; \
	    if ! $(GIT) submodule update --init --recursive --depth 1 "$(ISA_L)" 2>/dev/null; then \
	      echo "  module: submodule failed / not registered, cloning $(ISAL_URL)..."; \
	      tmp="$(ISA_L).tmp.$$$$"; \
	      rm -rf "$$tmp"; \
	      if $(GIT) clone --depth 1 "$(ISAL_URL)" "$$tmp" && [ -f "$$tmp/include/isa-l_crypto/aes_xts.h" ]; then \
	        if [ -d "$(ISA_L)" ]; then rmdir "$(ISA_L)" || rc=1; fi; \
	        if [ "$$rc" -eq 0 ]; then mv "$$tmp" "$(ISA_L)" || rc=1; fi; \
	      else \
	        rc=1; \
	      fi; \
	      rm -rf "$$tmp"; \
	    fi; \
	    if [ ! -f "$(ISAL_SENTINEL)" ]; then \
	      echo "  module: ERROR -- $(ISA_L) still not populated."; \
	      echo "  module:   check network access or set ISAL_URL="; \
	      rc=1; \
	    fi; \
	  fi; \
	fi; \
	exit $$rc

BEARSSL_LIB   := $(BEARSSL)/build/libbearssl.a
BEARSSL_STATE := $(BEARSSL)/build/.bearssl-state
BEARSSL_SRCS  := $(wildcard $(BEARSSL)/src/*.c $(BEARSSL)/src/*/*.c)
BEARSSL_DEPS  := $(BEARSSL_STATE) $(MODULE)/overrides.h $(BEARSSL_SRCS) \
                 $(wildcard $(BEARSSL)/inc/*.h $(BEARSSL)/src/*.h $(BEARSSL)/src/*/*.h)
BEARSSL_CC    := $(HOSTCC) -nostdlib -nostdinc -isystem $(BSD_HDRS) -O3 -march=znver2 -mgeneral-regs-only -g \
                 -ffreestanding -ffunction-sections -fdata-sections -fvisibility=hidden \
                 -include "$(abspath $(MODULE)/overrides.h)"

$(BEARSSL_STATE): FORCE | modules
	@test -f $(BEARSSL)/src/ssl/ssl_engine.c || \
	  { echo "module/BearSSL is not populated; run: make modules"; exit 1; }
	@mkdir -p $(BEARSSL)/build
	@tmp="$@.tmp.$$$$"; \
	{ printf 'BEARSSL_CC=%s\n' "$(BEARSSL_CC)"; \
	  find "$(BEARSSL)/src" -type f -name '*.c' | sort; } > "$$tmp"; \
	if test -f "$@" && cmp -s "$$tmp" "$@"; then rm -f "$$tmp"; else mv -f "$$tmp" "$@"; fi

$(BEARSSL_LIB): $(BEARSSL_DEPS) | modules
	@test -f $(BEARSSL)/src/ssl/ssl_engine.c || \
	  { echo "module/BearSSL is not populated; run: make modules"; exit 1; }
	@mkdir -p $(BEARSSL)/build/obj
	@force_rebuild=0; \
	if [ ! -f "$@" ] || [ "$(MODULE)/overrides.h" -nt "$@" ] || [ "$(BEARSSL_STATE)" -nt "$@" ] || \
	   [ -n "$$(find "$(BEARSSL)/inc" "$(BEARSSL)/src" -type f -name '*.h' -newer "$@" -print -quit 2>/dev/null)" ]; then \
	  force_rebuild=1; \
	  rm -rf "$(BEARSSL)/build/obj"; \
	  mkdir -p "$(BEARSSL)/build/obj"; \
	fi; \
	find "$(BEARSSL)/build/obj" -type f -name '*.o' -exec sh -ec '\
	  for o do \
	    rel="$${o#$(BEARSSL)/build/obj/}"; \
	    src="$(BEARSSL)/src/$${rel%.o}.c"; \
	    if [ ! -f "$$src" ]; then rm -f "$$o"; fi; \
	  done' sh {} +; \
	find "$(BEARSSL)/src" -type f -name '*.c' -exec sh -ec '\
	  force="$$1"; shift; \
	  for f do \
	    o="$(BEARSSL)/build/obj/$${f#$(BEARSSL)/src/}"; o="$${o%.c}.o"; \
	    mkdir -p "$$(dirname "$$o")"; \
	    if [ "$$force" -eq 1 ] || [ ! -f "$$o" ] || [ "$$f" -nt "$$o" ]; then \
	      tmp_o="$$o.tmp.$$$$"; \
	      rm -f "$$tmp_o"; \
	      if $(BEARSSL_CC) -W -Wall -Os -fPIC -I"$(BEARSSL)/src" -I"$(BEARSSL)/inc" -c -o "$$tmp_o" "$$f"; then \
	        mv -f "$$tmp_o" "$$o"; \
	      else \
	        rm -f "$$tmp_o"; \
	        printf "bearssl: failed to compile %s\n" "$$f"; exit 1; \
	      fi; \
	    fi; \
	  done' sh "$$force_rebuild" {} +
	@set -e; \
	obj_list="$(BEARSSL)/build/.objects.list.$$$$"; \
	tmp_ar="$@.tmp.$$$$"; \
	trap 'rm -f "$$obj_list" "$$tmp_ar"' EXIT; \
	find "$(BEARSSL)/src" -type f -name '*.c' | sort | sed 's|^$(BEARSSL)/src/|$(BEARSSL)/build/obj/|; s|\.c$$|.o|' > "$$obj_list"; \
	echo "  bearssl: $$(wc -l < "$$obj_list" | tr -d ' ') objects total"; \
	rm -f "$$tmp_ar"; \
	xargs $(HOSTAR) crs "$$tmp_ar" < "$$obj_list"; \
	mv -f "$$tmp_ar" "$@"

ISAL_OBJDIR := $(ISA_L)/bin/ps5-zen2-minimal
ISAL_LIB    := $(ISA_L)/bin/isa-l_crypto.a
ISAL_CFLAGS := -O3 -fPIC -ffunction-sections -fdata-sections -fno-stack-protector \
               -U_FORTIFY_SOURCE -DNO_COMPAT_ISAL_CRYPTO_API_2_24 -DSAFE_PARAM \
               -I$(ISA_L)/include
ISAL_ASFLAGS := -f elf64 -D SAFE_DATA -I$(ISA_L)/ -I$(ISA_L)/include/ \
                -I$(ISA_L)/aes/ -I$(ISA_L)/sha256_mb/ -I$(ISA_L)/intel-ipsec-mb/lib/
ISAL_OBJS := $(ISAL_OBJDIR)/isa_l_crypto_ps5_minimal.o \
             $(ISAL_OBJDIR)/keyexp_128.o \
             $(ISAL_OBJDIR)/cbc_dec_128_x8_avx.o \
             $(ISAL_OBJDIR)/XTS_AES_128_enc_expanded_key_avx.o \
             $(ISAL_OBJDIR)/XTS_AES_128_dec_expanded_key_avx.o \
             $(ISAL_OBJDIR)/isa_l_crypto_ps5_sha256_zen2.o \
             $(ISAL_OBJDIR)/sha256_ni_x1.o

$(ISAL_OBJDIR): | modules
	mkdir -p $@

$(ISAL_OBJDIR)/isa_l_crypto_ps5_minimal.o: $(MODULE)/isa_l_crypto_ps5_minimal.c | $(ISAL_OBJDIR) modules
	$(HOSTCC) $(ISAL_CFLAGS) -c $< -o $@
$(ISAL_OBJDIR)/isa_l_crypto_ps5_sha256_zen2.o: $(MODULE)/isa_l_crypto_ps5_sha256_zen2.asm | $(ISAL_OBJDIR)
	$(NASM) $(ISAL_ASFLAGS) $< -o $@
$(ISAL_OBJDIR)/keyexp_128.o: $(ISA_L)/aes/keyexp_128.asm | $(ISAL_OBJDIR) modules
	$(NASM) $(ISAL_ASFLAGS) $< -o $@
$(ISAL_OBJDIR)/cbc_dec_128_x8_avx.o: $(ISA_L)/aes/cbc_dec_128_x8_avx.asm | $(ISAL_OBJDIR) modules
	$(NASM) $(ISAL_ASFLAGS) $< -o $@
$(ISAL_OBJDIR)/XTS_AES_128_enc_expanded_key_avx.o: $(ISA_L)/aes/XTS_AES_128_enc_expanded_key_avx.asm | $(ISAL_OBJDIR) modules
	$(NASM) $(ISAL_ASFLAGS) $< -o $@
$(ISAL_OBJDIR)/XTS_AES_128_dec_expanded_key_avx.o: $(ISA_L)/aes/XTS_AES_128_dec_expanded_key_avx.asm | $(ISAL_OBJDIR) modules
	$(NASM) $(ISAL_ASFLAGS) $< -o $@
$(ISAL_OBJDIR)/sha256_ni_x1.o: $(ISA_L)/sha256_mb/sha256_ni_x1.asm | $(ISAL_OBJDIR) modules
	$(NASM) $(ISAL_ASFLAGS) $< -o $@

$(ISAL_LIB): $(ISAL_OBJS)
	$(HOSTAR) crs $@ $(ISAL_OBJS)
	$(HOSTSTRIP) -d -R .comment $@

src/uelf/crt.o: src/uelf/crt.asm
	$(YASM) src/uelf/crt.asm -f elf64 -o $@

src/uelf/uelf: $(wildcard src/uelf/*.c) $(wildcard src/uelf/*.h) \
               include/fpkg-control.h include/fpkg-resume.h \
               include/fpkg-firmware-profile.h include/fpkg-firmware-policy.h \
               src/uelf/crt.o $(BEARSSL_LIB) $(ISAL_LIB) $(BUILD_CONFIG)
	$(HOSTCC) -Wl,-Bsymbolic -Wl,-gc-sections -ffunction-sections -fdata-sections \
	  $(UELF_OPT) $(UELF_ARCH) -g -Iinclude -iquote $(MODULE) -isystem $(BSD_HDRS) -isystem $(ISA_L)/include \
	  -nostdinc -nostdlib -mgeneral-regs-only -fno-stack-protector -fPIE -fPIC \
	  -shared -fvisibility=hidden -ffreestanding src/uelf/crt.o \
	  -DKSTUFF_OBS=$(KSTUFF_OBS) -DFPKG_ENABLE_FW_14_PLUS=$(FPKG_FW_14_PLUS) $(wildcard src/uelf/*.c) \
	  $(BEARSSL_LIB) $(ISAL_LIB) \
	  -o $@ -Wl,-z,max-page-size=4096

src/uelf/uelf.bin: src/uelf/uelf
	$(HOSTOBJCOPY) --strip-all $< $@

src/core/end_shim.o: src/core/end_shim.S $(BUILD_CONFIG)
	$(CC) $(CPPFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(FREESTANDING) kstuff.elf
	find src build -name '*.d' -delete 2>/dev/null || true
	rm -f src/kelf src/kelf.unstripped src/kelf.o src/core/shellcore_hooks/fpkg_mount.bin src/core/shellcore_hooks/fpkg_resume.bin src/structs.inc
	rm -f src/uelf/uelf src/uelf/uelf.bin src/uelf/crt.o
	rm -f $(BUILD_CONFIG)
	rm -rf $(FPKG_BUILD)
	rm -rf $(ISAL_OBJDIR) $(ISAL_LIB)
	rm -rf $(BEARSSL)/build/obj $(BEARSSL_LIB) $(BEARSSL_STATE)

.PHONY: all clean modules

-include $(OBJS:.o=.d)
