# onnx/: rknpu_ep, the ONNX Runtime plugin provider for the RK3588 NPU
#
#   make headers   the ONNX Runtime headers (get-headers.sh), once, before the rest
#   make win       build/win/rknpu_ep.dll for ARM64 Windows, with llvm-mingw
#                  (LLVM_MINGW=its directory), and rknpu_ep_fake.dll
#   make host      build/host/: librknpu_ep_fake.so and gemmtest, on Linux
#   make check     run gemmtest and convtest
#   make time      gemmtest --time: the CPU's work around the NPU
#
# The fake ones carry port/test/xport_fake.c with charsiu's RK3588 simulator in
# place of the driver: the same provider and the same register streams, computed
# on the CPU. test/test_ep.py runs them in a real ONNX Runtime.
#
# SPDX-License-Identifier: GPL-2.0-only

TOP     := ..
CHARSIU := $(TOP)/external/charsiu
PORT    := $(TOP)/port
B       := build
ORT     ?= $(B)/ort

LLVM_MINGW ?=
WBIN    := $(if $(LLVM_MINGW),$(LLVM_MINGW)/bin/)aarch64-w64-mingw32-

INC     := -I. -I$(ORT) -I$(CHARSIU)/include -I$(CHARSIU)/third_party -I$(TOP)/include -I$(PORT)
CFLAGS_C   := -O2 -std=c11 -ffp-contract=off -Wall -Wextra
CFLAGS_CXX := -O2 -std=c++17 -Wall -Wextra

COMMON  := npu_gemm.c conv_layer.c npu_conv.c $(CHARSIU)/src/job_rk3588.c $(PORT)/device_rknpu.c
HEADERS := npu_gemm.h npu_dev.h npu_conv.h conv_layer.h test/conv_sim.h
FAKE    := $(CHARSIU)/src/npu3588_sim.c $(PORT)/test/xport_fake.c
WINDEV  := $(PORT)/xport_win.c $(PORT)/xport_d3dkmt.c $(PORT)/compat/compat_win.c

vpath %.c . $(CHARSIU)/src $(PORT) $(PORT)/test $(PORT)/compat test
objs = $(patsubst %.c,$(B)/$(1)/%.o,$(notdir $(2)))

all: win

headers:
	./get-headers.sh $(ORT)

# ---- Windows

WDEFS   := -I$(PORT)/compat -DCHARSIU_COMPAT_DLL $(INC) -DCHARSIU_BUILD=\"rknpu_ep\" \
           -Wno-void-pointer-to-int-cast -Wno-int-to-void-pointer-cast -Wno-unused-function
WLIBS   := -static -lpthread -lpowrprof -lsynchronization -lws2_32

$(B)/win/obj/%.o: %.c $(HEADERS) | $(B)/win/obj
	$(WBIN)clang $(CFLAGS_C) $(WDEFS) -c -o $@ $<
$(B)/win/fobj/%.o: %.c $(HEADERS) | $(B)/win/fobj
	$(WBIN)clang $(CFLAGS_C) $(WDEFS) -DRKNPU_FAKE_SIM -c -o $@ $<
$(B)/win/obj/rknpu_ep.o: rknpu_ep.cpp $(HEADERS) | $(B)/win/obj
	$(WBIN)clang++ $(CFLAGS_CXX) -Wno-ignored-attributes -I. -I$(ORT) -c -o $@ $<

$(B)/win/rknpu_ep.dll: $(B)/win/obj/rknpu_ep.o $(call objs,win/obj,$(COMMON) $(WINDEV))
	$(WBIN)clang++ -shared -o $@ $^ $(WLIBS)
$(B)/win/rknpu_ep_fake.dll: $(B)/win/obj/rknpu_ep.o $(call objs,win/fobj,$(COMMON) $(FAKE) $(PORT)/compat/compat_win.c)
	$(WBIN)clang++ -shared -o $@ $^ $(WLIBS)

# the convolution alone, for a board: convtest.exe --board, --bench
$(B)/win/convtest.exe: $(call objs,win/obj,test/convtest.c $(COMMON) $(WINDEV))
	$(WBIN)clang -o $@ $^ $(WLIBS)

win: $(B)/win/rknpu_ep.dll $(B)/win/rknpu_ep_fake.dll $(B)/win/convtest.exe

# ---- Linux host

HDEFS   := $(INC) -DCHARSIU_BUILD=\"host-fake\" -DRKNPU_FAKE_SIM -fPIC -fvisibility=hidden

$(B)/host/obj/%.o: %.c $(HEADERS) | $(B)/host/obj
	$(CC) $(CFLAGS_C) $(HDEFS) -c -o $@ $<
$(B)/host/obj/rknpu_ep.o: rknpu_ep.cpp $(HEADERS) | $(B)/host/obj
	$(CXX) $(CFLAGS_CXX) -fPIC -fvisibility=hidden -I. -I$(ORT) -c -o $@ $<

$(B)/host/librknpu_ep_fake.so: $(B)/host/obj/rknpu_ep.o $(call objs,host/obj,$(COMMON) $(FAKE))
	$(CXX) -shared -Wl,--no-undefined -o $@ $^ -lm -lpthread
$(B)/host/gemmtest: $(call objs,host/obj,test/gemmtest.c $(COMMON) $(FAKE))
	$(CC) -o $@ $^ -lm -lpthread

$(B)/host/convtest: $(call objs,host/obj,test/convtest.c $(COMMON) $(FAKE))
	$(CC) -o $@ $^ -lm -lpthread

host: $(B)/host/librknpu_ep_fake.so $(B)/host/gemmtest $(B)/host/convtest

check: $(B)/host/gemmtest $(B)/host/convtest
	$(B)/host/convtest
	# the board's sweep, a few of its shapes: exact, and a wrong bit is seen
	RKNPU_FAKE_SOC=3588 CONVTEST_EVERY=150 $(B)/host/convtest --sweep
	RKNPU_FAKE_SOC=3588 RKNPU_FAKE_WRONG=1350 CONVTEST_EVERY=150 $(B)/host/convtest --sweep > $(B)/host/sweep.txt; \
	    test $$? = 1 && grep '^FAIL: 1$$' $(B)/host/sweep.txt
	RKNPU_FAKE_SOC=3588 CONVTEST_SEED=1 $(B)/host/convtest --soak 0.1
	RKNPU_FAKE_SOC=3588 RKNPU_FAKE_REPORT=1 $(B)/host/gemmtest
	# one job's result with a bit wrong must be seen, and nothing else
	RKNPU_FAKE_SOC=3588 RKNPU_FAKE_WRONG=7 $(B)/host/gemmtest > $(B)/host/wrong.txt; \
	    test $$? = 1 && grep '^FAIL: 1514 of 1515 products exact' $(B)/host/wrong.txt

time: $(B)/host/gemmtest
	RKNPU_FAKE_SOC=3588 $(B)/host/gemmtest --time

$(B)/win/obj $(B)/win/fobj $(B)/host/obj:
	mkdir -p $@

clean:
	rm -rf $(B)

.PHONY: all headers win host check time clean
