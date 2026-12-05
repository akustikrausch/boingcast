# Makefile - the BoingCast build: one tree, two worlds. The host PC for fast
# turnaround, GCC 16 (or vbcc) for the real 68020 iron.
#   make pc          C modules and tests with the host compiler
#   make test-pc     run the PC tests
#   make amiga       the same with m68k-amigaos-gcc 16 for AmigaOS (68020)
#   make amiga TOOLCHAIN=vbcc   the same with vbcc
#   make SANITIZE=1  PC build with ASan/UBSan (let the sanitizers hunt)
# GCC: the amigadev/crosstools:m68k-amigaos image has the compiler, vasm,
# the NDK 3.2 with the Roadshow includes and the AHI includes, nothing else
# to fetch. vbcc: VBCC points at a vbcc built from source (vc, vbccm68k,
# vasm, vlink), NDK and AHIDEV at the NDK 3.2 and the AHI developer files.

TOOLCHAIN ?= gcc
VBCC     ?= /opt/vbcc
NDK      ?= /opt/ndk-dl
NDK_INC  := -I$(NDK)/SANA+RoadshowTCP-IP/netinclude -I$(NDK)/Include_H
AHIDEV   ?= /opt/ahidev/AHI/Developer
comma    := ,
CC       ?= cc
CFLAGS   ?= -O2
PCFLAGS  := -std=c99 -pedantic -Wall -Wextra -Werror -Wno-unused-function $(CFLAGS)
SANFLAGS :=
ifeq ($(SANITIZE),1)
SANFLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -g
endif
PCFLAGS  += $(SANFLAGS)
VC       := VBCC=$(VBCC) PATH=$(VBCC)/bin:$$PATH vc +aos68k
AFLAGS   := -c99 -O2 -cpu=68020 -DBC_AMIGA -warn=-1 -dontwarn=307 -dontwarn=166 -dontwarn=163 -dontwarn=81 -dontwarn=167 -dontwarn=65 -dontwarn=153
M68K_GCC ?= m68k-amigaos-gcc
GFLAGS   := -O2 -m68020 -mlra -noixemul -std=gnu99 -DBC_AMIGA -Wall -Wno-pointer-sign -Wno-stringop-truncation -Wno-unused-function

# What differs between the two Amiga compilers: the compiler call (AM_CC,
# with AM_LIBS after the sources), the startup-less AHI driver (AM_DRV,
# AM_DRV_LIBS), orlp's Ed25519 files (ED_CC), the assembler and the AHI
# header the mode file is made from. The assembler sources go through vasm
# into hunk objects with both.
ifeq ($(TOOLCHAIN),vbcc)
AM_CC       := $(VC) $(AFLAGS) $(NDK_INC) -I$(AHIDEV)/include/C
AM_LIBS     := -lamiga
AM_DRV      := $(AM_CC) -nostdlib
AM_DRV_LIBS := -L$(VBCC)/targets/m68k-amigaos/lib -lvc -lamiga
# Here be dragons: vbcc 0.9h -O2 miscompiles orlp's ge/fe code (Ed25519
# base-point multiply wrong on a real A1200; -O0 verified right), so this part
# is built without optimisation. Correct beats fast, every single frame.
ED_CC       := $(VC) -c99 -O0 -cpu=68020 -DED25519_NO_SEED -warn=-1 -dontwarn=166 -dontwarn=163 -dontwarn=81 -dontwarn=307 -dontwarn=168
VASM        := $(VBCC)/bin/vasmm68k_mot
AHI_H       := $(AHIDEV)/include/C/devices/ahi.h
else
AM_CC       := $(M68K_GCC) $(GFLAGS)
AM_LIBS     :=
# the driver's first code must stay first: -fno-toplevel-reorder (see
# boingcast_audio.c)
AM_DRV      := $(AM_CC) -fno-toplevel-reorder -nostartfiles
AM_DRV_LIBS :=
ED_CC       := $(M68K_GCC) -O2 -m68020 -mlra -noixemul -std=gnu99 -DED25519_NO_SEED
VASM        := vasmm68k_mot
AHI_H       := $(dir $(shell command -v $(M68K_GCC)))../m68k-amigaos/include/devices/ahi.h
endif

CORE_SRC := src/core/bc_error.c src/audio/bc_ring.c src/audio/bc_alac.c src/audio/bc_tone.c src/audio/bc_mirror_core.c \
            src/crypto/bc_chacha20.c src/crypto/bc_poly1305.c src/crypto/bc_aead.c \
            src/crypto/bc_dispatch.c src/crypto/bc_hash.c src/crypto/bc_sha512.c \
            src/crypto/bc_bignum.c src/crypto/bc_srp.c src/crypto/bc_fe25519.c \
            src/core/bc_tlv8.c src/core/bc_bplist.c src/core/bc_sender.c src/crypto/bc_md5.c \
            src/core/bc_rng.c src/net/bc_mdns.c src/crypto/bc_narrow.c \
            src/crypto/bc_sha256.c src/crypto/bc_tls.c src/core/bc_cast.c src/core/bc_cast_art.c src/core/bc_title.c
APP_SRC  := src/app/bc_cli.c src/audio/bc_wav.c src/engine/bc_engine.c
# The coprocessors: the WarpOS PowerPC (the 68k loader plus the PowerPC code
# riding along as plain data, regenerated with make ppc-blob, needs a
# PowerPC gcc) and the ZZ9000's ARM (through zz9k.library).
COPROC_AM := src/host/amiga/bc_coproc.c src/host/amiga/bc_ppc.c src/crypto/ppc/bc_ppc_place.c \
             src/host/amiga/bc_zz9k.c
PPC_SRC  := src/crypto/ppc/bc_ppc_main.c src/crypto/bc_sha512.c src/crypto/bc_aead.c src/crypto/bc_chacha20.c src/crypto/bc_poly1305.c $(addprefix third_party/ed25519/src/,fe.c ge.c sc.c sha512.c \
            keypair.c sign.c verify.c x25519_raw.c)
ASM_AM   := src/crypto/m68k/chacha20_68k.s src/crypto/m68k/poly1305_68k.s src/crypto/m68k/montmul_68k.s \
            src/crypto/m68k/montsqr_68k.s src/crypto/m68k/fe25519_68k.s
ASM_OBJ  := $(patsubst src/%.s,build/amiga/asm/%.o,$(ASM_AM))
ED_SRC   := $(addprefix third_party/ed25519/src/,add_scalar.c fe.c ge.c key_exchange.c \
            keypair.c sc.c sha512.c sign.c verify.c x25519_raw.c)
TESTS    := test_basics test_crypto test_hash test_srp test_codec test_ed25519 test_mirror test_title

PC_DIR   := build/pc
AM_DIR   := build/amiga
# third-party code: built with relaxed warnings (not our dance floor), linked
# into every test
ED_OBJ_PC := $(patsubst third_party/%.c,$(PC_DIR)/tp/%.o,$(ED_SRC)) $(PC_DIR)/tp/bc_curve25519.o
ED_OBJ_AM := $(patsubst third_party/%.c,$(AM_DIR)/tp/%.o,$(ED_SRC)) $(AM_DIR)/tp/bc_curve25519.o
# the Amiga programs need only this much of it; the tests link both versions
# and compare
ED_OBJ_APP := $(addprefix $(AM_DIR)/tp/ed25519/src/,sc.o sha512.o) $(AM_DIR)/tp/bc_curve25519.o
$(PC_DIR)/tp/%.o: third_party/%.c
	@mkdir -p $(dir $@)
	$(CC) -std=c99 -O2 -DED25519_NO_SEED $(subst undefined,,$(subst address$(comma),address,$(SANFLAGS))) -c -o $@ $<
# orlp's curve code on the 68k field (bc_fe25519), for both worlds
CURVE_DEP := $(wildcard src/crypto/bc_curve25519*.h) src/crypto/bc_fe25519.h src/crypto/bc_dispatch.h third_party/ed25519/src/ge.c
$(PC_DIR)/tp/bc_curve25519.o: src/crypto/bc_curve25519.c $(CURVE_DEP)
	@mkdir -p $(dir $@)
	$(CC) -std=c99 -O2 $(subst undefined,,$(subst address$(comma),address,$(SANFLAGS))) -c -o $@ $<
$(AM_DIR)/tp/bc_curve25519.o: src/crypto/bc_curve25519.c $(CURVE_DEP)
	@mkdir -p $(dir $@)
	$(ED_CC) -c -o $@ $<
$(AM_DIR)/tp/%.o: third_party/%.c
	@mkdir -p $(dir $@)
	$(ED_CC) -c -o $@ $<
# 68k assembler sources: Motorola syntax, vasm, hunk objects
$(AM_DIR)/asm/%.o: src/%.s
	@mkdir -p $(dir $@)
	$(VASM) -quiet -Fhunk -nowarn=62 -o $@ $<

.PHONY: all pc amiga amiga-68k test-pc clean version
all: pc

# src/bc_version.h from VERSION and git (rewritten only when it changes, so
# no needless rebuild of the whole world)
version:
	python3 -I tools/make_version.py src/bc_version.h
src/bc_version.h: VERSION
	python3 -I tools/make_version.py $@

pc: $(addprefix $(PC_DIR)/,$(TESTS)) $(PC_DIR)/boingcast-pc $(PC_DIR)/bc-bench

$(PC_DIR)/bc-bench: bench/main_bench.c bench/bc_bench.c src/host/posix/bc_host_posix.c $(CORE_SRC) $(ED_OBJ_PC) $(wildcard src/*/*.h)
	@mkdir -p $(PC_DIR)
	$(CC) $(PCFLAGS) -o $@ bench/main_bench.c bench/bc_bench.c src/host/posix/bc_host_posix.c $(CORE_SRC) $(ED_OBJ_PC)

$(PC_DIR)/boingcast-pc: src/app/main_posix.c src/host/posix/bc_host_posix.c $(APP_SRC) $(CORE_SRC) $(ED_OBJ_PC) $(wildcard src/*/*.h)
	@mkdir -p $(PC_DIR)
	$(CC) $(PCFLAGS) -o $@ src/app/main_posix.c src/host/posix/bc_host_posix.c $(APP_SRC) $(CORE_SRC) $(ED_OBJ_PC)
# amiga-68k: everything the cross compiler makes; BoingCast.ppc needs a host
# compiler too (tools/ppc_pack.c)
amiga: amiga-68k $(AM_DIR)/BoingCast.ppc
amiga-68k: version $(addprefix $(AM_DIR)/,$(TESTS)) $(AM_DIR)/BoingCast $(AM_DIR)/BoingCastBench $(AM_DIR)/boingcast.audio \
       $(AM_DIR)/BOINGCAST

# The AHI driver: a bare library without C startup code (vbcc needs the AHI
# 4 developer includes, AHIDEV=...), and its mode file for DEVS:AudioModes.
$(AM_DIR)/boingcast.audio: $(AM_DIR)/asm/ahi/bc_ahi_regs.o src/ahi/boingcast_audio.c src/ahi/bc_audio_port.h src/audio/bc_ring.c src/host/amiga/bc_lvo.h
	@mkdir -p $(AM_DIR)
	$(AM_DRV) -o $@ src/ahi/boingcast_audio.c src/audio/bc_ring.c $(AM_DIR)/asm/ahi/bc_ahi_regs.o $(AM_DRV_LIBS)
# Catalogs for LOCALE:Catalogs/<language>/, so BoingCast speaks your tongue
# (folder names in UTF-8 here; the installer copies them under their Latin-1
# names).
CT_FILES := $(wildcard locale/*.ct)
.PHONY: catalogs
catalogs: src/cx/bc_strings.h
	python3 -I tools/catalog.py check locale/BoingCast.cd $(CT_FILES)
	python3 -I tools/build_catalogs.py $(AM_DIR)/catalogs $(CT_FILES)
src/cx/bc_strings.h: locale/BoingCast.cd tools/catalog.py
	python3 -I tools/catalog.py header locale/BoingCast.cd $@
$(AM_DIR)/BOINGCAST: tools/make_audiomode.py
	@mkdir -p $(AM_DIR)
	python3 -I tools/make_audiomode.py $(AHI_H) $@

$(AM_DIR)/BoingCastBench: bench/main_bench.c bench/bc_bench.c src/host/amiga/bc_host_amiga.c $(COPROC_AM) $(CORE_SRC) $(ASM_OBJ) $(ED_OBJ_APP) $(wildcard src/*/*.h)
	@mkdir -p $(AM_DIR)
	$(AM_CC) -o $@ bench/main_bench.c bench/bc_bench.c src/host/amiga/bc_host_amiga.c $(COPROC_AM) $(CORE_SRC) $(ASM_OBJ) $(ED_OBJ_APP) $(AM_LIBS)


# The main act, the CLI for AmigaOS (vbcc: needs the NDK 3.2 includes with
# the Roadshow SDK, kept outside the repository, NDK=...).
$(AM_DIR)/BoingCast: src/app/main_amiga.c src/cx/bc_cx.c src/cx/bc_gui.c src/cx/bc_glyph.c src/cx/bc_mirror.c src/cx/bc_offload.c src/cx/bc_hippo.c src/cx/bc_strings.h src/host/amiga/bc_host_amiga.c $(COPROC_AM) $(APP_SRC) $(CORE_SRC) $(ASM_OBJ) $(ED_OBJ_APP) src/bc_version.h $(wildcard src/*/*.h)
	@mkdir -p $(AM_DIR)
	$(AM_CC) -o $@ src/app/main_amiga.c src/cx/bc_cx.c src/cx/bc_gui.c src/cx/bc_glyph.c src/cx/bc_mirror.c src/cx/bc_offload.c src/cx/bc_hippo.c src/host/amiga/bc_host_amiga.c $(COPROC_AM) $(APP_SRC) $(CORE_SRC) $(ASM_OBJ) $(ED_OBJ_APP) $(AM_LIBS)

$(PC_DIR)/%: tests/%.c $(CORE_SRC) $(ED_OBJ_PC) $(wildcard src/*/*.h) $(wildcard tests/*.h)
	@mkdir -p $(PC_DIR)
	$(CC) $(PCFLAGS) -o $@ $< $(CORE_SRC) $(ED_OBJ_PC)

$(AM_DIR)/%: tests/%.c $(CORE_SRC) $(ASM_OBJ) $(ED_OBJ_AM) $(wildcard src/*/*.h) $(wildcard tests/*.h)
	@mkdir -p $(AM_DIR)
	$(AM_CC) -o $@ $< $(CORE_SRC) $(ASM_OBJ) $(ED_OBJ_AM) $(AM_LIBS)

test-pc: pc
	@set -e; for t in $(TESTS); do ./$(PC_DIR)/$$t > $(PC_DIR)/$$t.tap || \
	  { cat $(PC_DIR)/$$t.tap; exit 1; }; tail -1 $(PC_DIR)/$$t.tap; done

# build/ may also hold screenshots and logs: only what make made goes
clean:
	rm -rf $(PC_DIR) $(AM_DIR)/tp $(AM_DIR)/asm $(AM_DIR)/catalogs
	rm -f $(AM_DIR)/BoingCast* $(AM_DIR)/BOINGCAST $(AM_DIR)/boingcast.audio $(AM_DIR)/test_*

# Oracle: the C++ sender's own test suite (tests/oracle/oracle_tests.cpp)
# thrown at the C port through tests/oracle/raop_sender.h, the elder judging
# the young one. Needs a checkout and a CMake build of airplay2-sender-cpp
# (its crypto library and Mbed TLS are used by the fake receiver only).
SENDER_SRC   ?= ../airplay2-sender-cpp
SENDER_BUILD ?= $(SENDER_SRC)/build
ORACLE_OBJ   := $(patsubst src/%.c,$(PC_DIR)/oracle/%.o,$(CORE_SRC))
.PHONY: oracle
oracle: $(PC_DIR)/oracle_tests $(PC_DIR)/oracle_mdns_tests
	./$(PC_DIR)/oracle_tests
	./$(PC_DIR)/oracle_mdns_tests
$(PC_DIR)/oracle_mdns_tests: tests/oracle/oracle_mdns_tests.cpp tests/oracle/raop_mdns.h $(ORACLE_OBJ) $(ED_OBJ_PC)
	$(CXX) -std=c++20 -O1 -g $(SANFLAGS) -Itests/oracle -I$(SENDER_SRC)/src -o $@ \
	  tests/oracle/oracle_mdns_tests.cpp $(ORACLE_OBJ) $(ED_OBJ_PC)
$(PC_DIR)/oracle/%.o: src/%.c $(wildcard src/*/*.h)
	@mkdir -p $(dir $@)
	$(CC) -std=c99 -O1 -g $(SANFLAGS) -c -o $@ $<
$(PC_DIR)/oracle_tests: tests/oracle/oracle_tests.cpp tests/oracle/raop_sender.h $(ORACLE_OBJ)
	$(CXX) -std=c++20 -O1 -g $(SANFLAGS) -Itests/oracle -I$(SENDER_SRC)/src \
	  -I$(SENDER_SRC)/third_party/ed25519/src -I$(SENDER_BUILD)/_deps/mbedtls-src/include \
	  -o $@ tests/oracle/oracle_tests.cpp $(ORACLE_OBJ) \
	  $(SENDER_BUILD)/libairplay_crypto.a $(SENDER_BUILD)/libed25519.a \
	  $(SENDER_BUILD)/_deps/mbedtls-build/library/libmbedcrypto.a

# End-to-end over real sockets against the Python fake receiver (AirPlay 1
# and AirPlay 2 transient): real packets, no mocks in between. Needs python3
# with pyca/cryptography.
.PHONY: e2e
$(PC_DIR)/test_search: tests/e2e/test_search.c src/host/posix/bc_host_posix.c $(APP_SRC) $(CORE_SRC) $(ED_OBJ_PC) $(wildcard src/*/*.h src/host/*.inc) tests/bc_test.h
	@mkdir -p $(PC_DIR)
	$(CC) $(PCFLAGS) -o $@ tests/e2e/test_search.c src/host/posix/bc_host_posix.c $(APP_SRC) $(CORE_SRC) $(ED_OBJ_PC)
e2e: $(PC_DIR)/boingcast-pc $(PC_DIR)/test_search
	sh tests/e2e/run_e2e.sh $(PC_DIR)/boingcast-pc

# Release folder and archive (build/release/BoingCast, BoingCast.lha), packed
# and ready for the scene. Not uploaded: publishing is the owner's decision.
.PHONY: release
release: amiga catalogs
	python3 -I tools/make_release.py $(AM_DIR) build/release

# BoingCast.ppc: the PowerPC block as the file the Amiga loads next to the
# program (only when WarpOS is there to wake up the second CPU).
$(AM_DIR)/BoingCast.ppc: tools/ppc_pack.c src/crypto/ppc/bc_ppc_blob.c src/crypto/ppc/bc_ppc_blob.h
	@mkdir -p $(AM_DIR) $(PC_DIR)
	$(CC) -std=c99 -O2 -o $(PC_DIR)/ppc_pack tools/ppc_pack.c src/crypto/ppc/bc_ppc_blob.c
	$(PC_DIR)/ppc_pack $@

# The PowerPC code for WarpOS, and its test under qemu-ppc (user mode): the
# generated block runs as raw bytes against the C exponentiation, on a 603e
# and on a 604e, the accelerator chips of old.
.PHONY: ppc-blob test-ppc
ppc-blob:
	tools/make_ppc_blob.sh src/crypto/ppc/bc_ppc_blob.c $(PPC_SRC)
test-ppc:
	@mkdir -p build/ppc
	powerpc-linux-gnu-gcc -std=c99 -O1 -static -DED25519_NO_SEED -o build/ppc/test_ppc_blob tests/ppc/test_ppc_blob.c \
	  src/crypto/bc_bignum.c src/crypto/bc_sha512.c src/crypto/bc_aead.c src/crypto/bc_chacha20.c src/crypto/bc_poly1305.c src/crypto/ppc/bc_ppc_blob.c src/crypto/ppc/bc_ppc_place.c \
	  $(addprefix third_party/ed25519/src/,fe.c ge.c sc.c sha512.c keypair.c sign.c verify.c x25519_raw.c)
	qemu-ppc -cpu 603e build/ppc/test_ppc_blob
	qemu-ppc -cpu 604e build/ppc/test_ppc_blob
