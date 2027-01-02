# port/: charsiu on Windows on Arm, over rknpu.sys (M4)
#
#   make win         build/win/*.exe for ARM64 Windows, with llvm-mingw
#                    (LLVM_MINGW=its directory, or its bin/ on PATH)
#   make host        build/host/: devtest and charsiu_run-fake, on Linux
#   make check       run devtest (CI)
#   make libm-check  the bundled expf/sinf/cosf/powf against this host's
#                    glibc, every float input; aarch64 Linux only (CI)
#   make sdot-check charsiu's SDOT kernels against its scalar ones, with the
#                    Windows build's flags; aarch64 Linux with SDOT (CI)
#   make int4-check MODEL=FILE  int4_prepare.c on Linux: a table found, made,
#                    refused, int8, the CPU (CI; FILE.aclip beside it)
#   make linux-ref   build/linux/: charsiu_run and charsiu_matmul for the
#                    board's Linux, static, from the same charsiu commit and
#                    with charsiu's own device.c (rocket): the reference side
#                    of 3686706:docs/history/2026-11-22-m4.md; aarch64 Linux only (CI)
#   make clean
#
# charsiu itself (external/charsiu) is compiled unchanged. src/device.c is
# replaced by device_rknpu.c, and compat/ supplies the POSIX pieces mingw
# lacks. See 3686706:docs/history/2026-11-22-m4.md.
#
# SPDX-License-Identifier: GPL-2.0-only

TOP      := ..
CHARSIU  := $(TOP)/external/charsiu
B        := build
COMMIT   := $(shell git -C $(CHARSIU) describe --always --abbrev=12 2>/dev/null || echo unknown)
PORTREV  := $(shell git -C $(TOP) describe --always --dirty --abbrev=12 2>/dev/null || echo unknown)

LLVM_MINGW ?=
WCC      := $(if $(LLVM_MINGW),$(LLVM_MINGW)/bin/)aarch64-w64-mingw32-clang
WOBJDUMP := $(if $(LLVM_MINGW),$(LLVM_MINGW)/bin/)llvm-objdump

# The same arithmetic as charsiu's own Linux build (gcc -std=c11, which does
# not contract a*b+c into an fma): clang contracts by default, so say off.
# Same text from gcc and from clang, CPU path, checked on the host.
CFLAGS_C := -O2 -std=c11 -ffp-contract=off -Wall -Wextra \
            -Wno-void-pointer-to-int-cast -Wno-int-to-void-pointer-cast -Wno-uninitialized
CPPFLAGS_C := -I$(CHARSIU)/include -I$(CHARSIU)/third_party -I$(TOP)/include -I.

# glibc's float math, which is ARM optimized-routines' (port/libm, v25.01):
# built as glibc builds it, with fma contraction, it matches glibc 2.39 on
# every float input (make libm-check). UCRT's expf is not glibc's, and a
# last-bit difference in a softmax can change a greedy token.
CFLAGS_M := -O2 -std=c11 -ffp-contract=fast -fno-builtin -w
LIBM_SRC := libm/expf.c libm/exp2f_data.c libm/sinf.c libm/cosf.c libm/sincosf_data.c \
            libm/powf.c libm/powf_log2_data.c libm/math_errf.c

# charsiu's own LLM list (its Makefile), minus src/device.c
LLM := $(CHARSIU)/src/gguf.c $(CHARSIU)/src/tokenizer.c $(CHARSIU)/src/llama.c \
       $(CHARSIU)/src/npuquant.c $(CHARSIU)/src/aclipcal.c $(CHARSIU)/src/npudev.c \
       $(CHARSIU)/src/npupool.c $(CHARSIU)/src/npufp16.c $(CHARSIU)/src/job.c \
       $(CHARSIU)/src/regcmd.c $(CHARSIU)/src/npu3588.c $(CHARSIU)/src/job_rk3588.c \
       $(CHARSIU)/src/npu356x.c $(CHARSIU)/src/membudget.c \
       $(CHARSIU)/src/prompt.c $(CHARSIU)/src/cpukern.c
# on Windows, two of them through a wrapper that lets their SDOT code in
LLM_WIN  := win/gguf_win.c win/npu3588_win.c \
            $(filter-out $(CHARSIU)/src/gguf.c $(CHARSIU)/src/npu3588.c,$(LLM))
INT4_WIN := int4_prepare.c win/spawn_win.c
WRAP     := -Wl,--wrap,llama_load
DEV_WIN  := device_rknpu.c xport_win.c xport_d3dkmt.c compat/compat_win.c
DEV_FAKE := device_rknpu.c test/xport_fake.c

WIN_EXE := $(B)/win/charsiu_run.exe $(B)/win/charsiu_matmul.exe $(B)/win/npu_gemm_test.exe \
           $(B)/win/charsiu_serve.exe $(B)/win/charsiu_check.exe $(B)/win/charsiu_ppl.exe \
           $(B)/win/charsiu_calibrate.exe $(B)/win/memavail.exe \
           $(B)/win/rk3588_gemm_test.exe $(B)/win/rk3588_gemm_bench.exe $(B)/win/npumcdmtest.exe \
           $(B)/win/npu_cache_test.exe $(B)/win/npu_cut_test.exe

all: win

# ---- Windows ---------------------------------------------------------------

LIBM_WOBJ := $(patsubst libm/%.c,$(B)/win/libm/%.o,$(LIBM_SRC))

$(B)/win/libm/%.o: libm/%.c | $(B)/win
	@mkdir -p $(B)/win/libm
	$(WCC) $(CFLAGS_M) -Ilibm -c $< -o $@

# 16 MiB of stack for every thread, as near Linux's 8 MiB default as matters
WLDFLAGS := -static -Wl,--stack,16777216 -lpthread -lpowrprof -lsynchronization -lws2_32
# 64-bit file sizes: without it a model of 2 GiB or more cannot be opened
WDEFS    = -D_FILE_OFFSET_BITS=64 -Icompat -I$(CHARSIU)/tools $(CPPFLAGS_C) -DCHARSIU_BUILD=\"$(COMMIT)-win-$(PORTREV)\"
WRC      := $(if $(LLVM_MINGW),$(LLVM_MINGW)/bin/)aarch64-w64-mingw32-windres

# Every exe carries win/utf8.manifest: the process code page is UTF-8, so a
# model path under a user name such as C:\Users\<Chinese name> reaches fopen
# and argv intact instead of through the ANSI code page.
$(B)/win/utf8.o: win/utf8.rc win/utf8.manifest | $(B)/win
	$(WRC) -I win -O coff -o $@ win/utf8.rc

# charsiu_run's chat line editor (tools/lineedit.c) is termios; win/lineedit_win.c
# stands in for it with plain lines
$(B)/win/charsiu_run.exe: $(CHARSIU)/tools/charsiu_run.c $(CHARSIU)/tools/chatcmd.c win/lineedit_win.c \
                          $(CHARSIU)/src/vision.c $(CHARSIU)/src/image.c \
                          $(LLM_WIN) $(INT4_WIN) $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | spawn.h $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS) $(WRAP)

$(B)/win/charsiu_matmul.exe: $(CHARSIU)/tools/charsiu_matmul.c $(CHARSIU)/src/job.c $(CHARSIU)/src/regcmd.c \
                             $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

$(B)/win/npu_gemm_test.exe: $(CHARSIU)/tools/npu_gemm_test.c $(LLM_WIN) $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

# charsiu serve: the same OpenAI endpoint as on Linux, over Winsock
$(B)/win/charsiu_serve.exe: $(CHARSIU)/tools/charsiu_serve.c $(CHARSIU)/src/vision.c $(CHARSIU)/src/image.c $(LLM_WIN) $(INT4_WIN) $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | spawn.h $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS) -lws2_32 $(WRAP)

# the int4 step table of a model that has none, started by int4_prepare.c in
# front of llama_load (--wrap, charsiu_run and charsiu_serve); the calibration
# text is compiled in, as charsiu's Makefile does it
$(B)/calib_text.h: $(CHARSIU)/tests/corpus/calib.txt
	mkdir -p $(B)
	od -An -v -tx1 $< | sed 's/ *\([0-9a-f][0-9a-f]\)/0x\1,/g' > $@

$(B)/win/charsiu_calibrate.exe: win/calibrate_win.c win/spawn_win.c $(LLM_WIN) $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o \
                                | $(CHARSIU)/tools/charsiu_calibrate.c $(B)/calib_text.h spawn.h $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -I$(B) -o $@ $^ $(WLDFLAGS)

# the gate charsiu pull runs on every download: the gguf parser (the device
# layer only because compat_win.c reports through it)
$(B)/win/charsiu_check.exe: $(CHARSIU)/tools/charsiu_check.c win/gguf_win.c $(CHARSIU)/src/job.c $(CHARSIU)/src/regcmd.c $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

# what compat_win.c calls available memory, checked on Windows (CI)
$(B)/win/memavail.exe: test/memavail.c $(CHARSIU)/src/job.c $(CHARSIU)/src/regcmd.c $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

# charsiu's perplexity and logits tool (its RK3588 day-one step 3 prints the
# logits fnv64 the board must match on the CPU and on the NPU)
$(B)/win/charsiu_ppl.exe: $(CHARSIU)/tools/charsiu_ppl.c $(LLM_WIN) $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

# charsiu's RK3588 board tests, unchanged: the int8 control and the int32
# accumulator against the CPU (day-one steps 1 and 2), and one job timed
$(B)/win/rk3588_gemm_test.exe: $(CHARSIU)/tools/rk3588_gemm_test.c $(CHARSIU)/src/job_rk3588.c \
                               $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

$(B)/win/rk3588_gemm_bench.exe: $(CHARSIU)/tools/rk3588_gemm_bench.c $(CHARSIU)/src/job_rk3588.c \
                                $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

# MCDM (docs/mcdm.md): the rknpumcdm adapter as D3DKMT and DXCore see it, one
# escaped GET_INFO, M1's counters, and `npumcdmtest burn`, which runs
# charsiu's rk3588_gemm_bench (built in with its main renamed) over the device
# layer and the D3DKMT transport; thunks and dxcore.dll resolved at run time
$(B)/win/rk3588_gemm_bench-lib.o: $(CHARSIU)/tools/rk3588_gemm_bench.c | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -Dmain=rk3588_bench_main -c -o $@ $<

$(B)/win/npumcdmtest.exe: $(TOP)/tools/npumcdmtest/npumcdmtest.c d3dkmt_min.h xport_d3dkmt.h \
                          $(TOP)/include/rknpu_escape.h $(TOP)/include/rknpu_mcdm.h \
                          $(B)/win/rk3588_gemm_bench-lib.o $(CHARSIU)/src/job_rk3588.c \
                          $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $(TOP)/tools/npumcdmtest/npumcdmtest.c $(B)/win/rk3588_gemm_bench-lib.o \
	    $(CHARSIU)/src/job_rk3588.c $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o $(WLDFLAGS)

# MCDM: jobs on cached heaps against the same jobs on write-combined ones
# (CHARSIU_MCDM_CACHED), bit by bit, for about 5 minutes
$(B)/win/npu_cache_test.exe: test/npucachetest.c $(CHARSIU)/src/job_rk3588.c \
                             $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS)

# an RK3588 core after a real job was cut off in the middle (rknpu.sys and
# rknpumcdm.sys; can hang the board)
$(B)/win/npu_cut_test.exe: test/npucuttest.c $(CHARSIU)/src/job_rk3588.c \
                           $(DEV_WIN) $(LIBM_WOBJ) $(B)/win/utf8.o | $(B)/win
	$(WCC) $(CFLAGS_C) $(WDEFS) -o $@ $^ $(WLDFLAGS) -lwinmm

# The math must come from libm.o, not from UCRT: no exe may import these.
win: $(WIN_EXE)
	@for e in $(WIN_EXE); do \
	    if $(WOBJDUMP) -p $$e | grep -E '^\s+[0-9]+\s+(expf|sinf|cosf|powf)$$'; then \
	        echo "$$e imports the CRT's float math"; exit 1; fi; \
	done
	@echo "win: $(WIN_EXE) (float math bundled)"

# ---- Linux host ------------------------------------------------------------

HCFLAGS := -O2 -std=c11 -Wall -Wextra -Werror $(CPPFLAGS_C) -DCHARSIU_BUILD=\"host-fake\"

$(B)/host/devtest: test/devtest.c $(DEV_FAKE) $(CHARSIU)/src/job.c $(CHARSIU)/src/regcmd.c \
                   $(TOP)/include/rknpu_ioctl.h $(TOP)/include/rknpu_regcmd.h \
                   $(TOP)/include/rknpu_regcmd_allow.h | $(B)/host
	$(CC) $(HCFLAGS) -o $@ test/devtest.c $(DEV_FAKE) $(CHARSIU)/src/job.c $(CHARSIU)/src/regcmd.c -lm -lpthread

# charsiu_run on the in-memory driver: run a real model through the device
# layer and the driver's checks (the text is garbage: nothing computes)
$(B)/host/charsiu_run-fake: $(CHARSIU)/tools/charsiu_run.c $(CHARSIU)/tools/chatcmd.c \
                            $(CHARSIU)/tools/lineedit.c $(CHARSIU)/src/vision.c $(CHARSIU)/src/image.c \
                            $(LLM) $(DEV_FAKE) | $(B)/host
	$(CC) -O2 -std=c11 $(CPPFLAGS_C) -DCHARSIU_BUILD=\"host-fake\" -o $@ $^ -lm -lpthread

# int4_prepare.c on Linux, in front of charsiu's own charsiu_run on the
# in-memory driver as an RK3576: test/int4test.sh
$(B)/host/charsiu_run-int4: $(CHARSIU)/tools/charsiu_run.c $(CHARSIU)/tools/chatcmd.c \
                            $(CHARSIU)/tools/lineedit.c $(CHARSIU)/src/vision.c $(CHARSIU)/src/image.c \
                            $(LLM) $(DEV_FAKE) int4_prepare.c test/spawn_posix.c | spawn.h $(B)/host
	$(CC) -O2 -std=c11 $(CPPFLAGS_C) -DCHARSIU_BUILD=\"host-int4\" -o $@ $^ -lm -lpthread $(WRAP)

# charsiu's perplexity tool through the device layer on an NPU that computes
# (xport_fake.c with RKNPU_FAKE_SIM, charsiu's RK3588 simulator behind it).
# Its logits hash must be the one charsiu's own desk build of the simulator
# prints (external/charsiu, build/charsiu_ppl_r88sim: no device layer at
# all), for int8 and for int4 weights: test/simhash.sh, in CI
$(B)/host/charsiu_ppl-sim: $(CHARSIU)/tools/charsiu_ppl.c $(CHARSIU)/src/npu3588_sim.c $(LLM) $(DEV_FAKE) \
                           | test/simmmu.h $(TOP)/drivers/rknpu/npudom.h $(B)/host
	$(CC) -O2 -std=c11 $(CPPFLAGS_C) -DCHARSIU_BUILD=\"host-sim\" -DRKNPU_FAKE_SIM -o $@ $^ -lm -lpthread

# charsiu's RK3588 board test on the in-memory driver (RKNPU_FAKE_SOC=3588):
# its streams through the driver's RK3588 rules; nothing computes, so the
# control fails by design and what is checked is that nothing is refused
$(B)/host/rk3588_gemm_test-fake: $(CHARSIU)/tools/rk3588_gemm_test.c $(CHARSIU)/src/job_rk3588.c \
                                 $(DEV_FAKE) | $(B)/host
	$(CC) -O2 -std=c11 $(CPPFLAGS_C) -DCHARSIU_BUILD=\"host-fake\" -o $@ $^ -lm -lpthread

# npu_cache_test on an NPU that computes behind caches that are not coherent
# (xport_fake.c, RKNPU_FAKE_SIM): make check runs it a second, and once more
# with a line left stale now and then, which it must find
$(B)/host/npu_cache_test-fake: test/npucachetest.c $(CHARSIU)/src/job_rk3588.c $(CHARSIU)/src/npu3588_sim.c \
                               $(DEV_FAKE) | test/simmmu.h $(TOP)/drivers/rknpu/npudom.h $(B)/host
	$(CC) $(HCFLAGS) -DRKNPU_FAKE_SIM -o $@ $^ -lm -lpthread

$(B)/host/npu_cut_test-fake: test/npucuttest.c $(CHARSIU)/src/job_rk3588.c $(CHARSIU)/src/npu3588_sim.c \
                             $(DEV_FAKE) | test/simmmu.h $(TOP)/drivers/rknpu/npudom.h $(B)/host
	$(CC) $(HCFLAGS) -DRKNPU_FAKE_SIM -fsanitize=address,undefined -o $@ $^ -lm -lpthread

# one IOMMU directory for each process (drivers/rknpu/npudom.h): two processes
# on the simulated RK3588, one of them with wrong strides
$(B)/host/domtest: test/domtest.c test/xport_fake.c $(CHARSIU)/src/job_rk3588.c $(CHARSIU)/src/npu3588_sim.c \
                   | test/simmmu.h $(TOP)/drivers/rknpu/npudom.h $(B)/host
	$(CC) $(HCFLAGS) -DRKNPU_FAKE_SIM -fsanitize=address,undefined -o $@ $^ -lm -lpthread

# the driver's own m3.c, iommu.c and hw.c on a made-up NPU, under programs that
# misbehave: as rknpu.sys has them, and as rknpumcdm.sys does (test/wdk: the
# kernel they are compiled against)
DRV      := $(addprefix $(TOP)/drivers/rknpu/,m3.c iommu.c hw.c)
DRV_H    := $(wildcard $(TOP)/drivers/rknpu/*.h test/wdk/*.h test/drvsim.h)
$(B)/host/drvtest $(B)/host/drvtest-mcdm: test/drvtest.c $(DRV) $(DRV_H) $(TOP)/include/rknpu_ioctl.h | $(B)/host
	$(CC) -O2 -std=gnu11 -Wall -Wextra -Werror -Wno-multichar -fsanitize=address,undefined \
	    -Itest/wdk -I$(TOP)/include $(if $(findstring mcdm,$@),-DRKNPU_MCDM) -o $@ test/drvtest.c $(DRV)

# rknpumcdm.sys's own job paths (command.c, escape.c, trio.c) on the same NPU,
# with a stand-in for dxgkrnl, caches the NPU does not snoop, and the driver's
# threads
DRVM     := $(addprefix $(TOP)/drivers/rknpumcdm/,command.c escape.c trio.c)
$(B)/host/triotest: test/triotest.c $(DRV) $(DRVM) $(DRV_H) $(wildcard $(TOP)/drivers/rknpumcdm/*.h) \
                    $(TOP)/include/rknpu_ioctl.h $(TOP)/include/rknpu_mcdm.h | $(B)/host
	$(CC) -O2 -std=gnu11 -Wall -Wextra -Werror -Wno-multichar -fsanitize=address,undefined \
	    -Itest/wdk -I$(TOP)/include -I$(TOP)/drivers/rknpumcdm -DRKNPU_MCDM -o $@ test/triotest.c $(DRV) $(DRVM) -lpthread

# The transport over that driver: device_rknpu.c and xport_d3dkmt.c as Windows
# has them, with test/win for windows.h and triokmt.c for the D3DKMT thunks.
# npu_cache_test-trio is npu_cache_test on it, with charsiu's simulator as the
# NPU.
TRIOF    := -O2 -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined
TRIOO    := $(B)/host/triosim.o $(B)/host/triokmt.o $(B)/host/xport_d3dkmt.o $(B)/host/triom3.o \
            $(B)/host/triohw.o $(B)/host/trioiommu.o $(B)/host/triocommand.o $(B)/host/trioescape.o $(B)/host/triotrio.o
TRIO_H   := $(DRV_H) $(wildcard $(TOP)/include/*.h $(TOP)/drivers/rknpumcdm/*.h test/*.h test/win/*.h *.h)
TRIOK    := $(TRIOF) -Wno-multichar -Itest/wdk -I$(TOP)/include -I$(TOP)/drivers/rknpumcdm -DRKNPU_MCDM
$(B)/host/triosim.o: test/triosim.c test/triotest.c $(TRIO_H) | $(B)/host
	$(CC) $(TRIOK) -Wno-unused-function -Wno-unused-variable -c -o $@ $<
$(B)/host/triom3.o $(B)/host/triohw.o $(B)/host/trioiommu.o: $(B)/host/trio%.o: $(TOP)/drivers/rknpu/%.c $(TRIO_H) | $(B)/host
	$(CC) $(TRIOK) -c -o $@ $<
$(B)/host/triocommand.o $(B)/host/trioescape.o $(B)/host/triotrio.o: $(B)/host/trio%.o: $(TOP)/drivers/rknpumcdm/%.c $(TRIO_H) | $(B)/host
	$(CC) $(TRIOK) -c -o $@ $<
$(B)/host/triokmt.o: test/triokmt.c $(TRIO_H) | $(B)/host
	$(CC) $(TRIOF) -Wno-format -Wno-cast-function-type -Wno-unused-function -D_WIN32 -Itest/win -Itest -I$(TOP)/include -I. -c -o $@ $<
$(B)/host/xport_d3dkmt.o: xport_d3dkmt.c $(TRIO_H) | $(B)/host
	$(CC) $(TRIOF) -Wno-format -D_WIN32 -Itest/win -I$(TOP)/include -I. -c -o $@ $<
$(B)/host/trioxtest: test/trioxtest.c device_rknpu.c $(CHARSIU)/src/job.c $(CHARSIU)/src/regcmd.c $(TRIOO)
	$(CC) $(HCFLAGS) -fsanitize=address,undefined -o $@ $^ -lm -lpthread
$(B)/host/npu_cache_test-trio: test/npucachetest.c test/triocache.c device_rknpu.c $(CHARSIU)/src/job_rk3588.c \
                               $(CHARSIU)/src/npu3588_sim.c $(TRIOO)
	$(CC) $(HCFLAGS) -fsanitize=address,undefined -o $@ $^ -lm -lpthread

# MCDM M0: the escape tunnel's layout, checks, errnos and a round trip
# through a stand-in for drivers/rknpumcdm/escape.c
$(B)/host/escapetest: test/escapetest.c xport_d3dkmt.h $(TOP)/include/rknpu_escape.h \
                      $(TOP)/include/rknpu_ioctl.h | $(B)/host
	$(CC) $(HCFLAGS) -pedantic -o $@ test/escapetest.c

# MCDM M1: the Render path's job packing and checks, the driver's job record
# from Render to SubmitCommand, the status record, the WAIT outcome and the
# heap allocator (include/rknpu_mcdm.h, nmpriv.h, mcdm_heap.h)
$(B)/host/mcdmtest: test/mcdmtest.c xport_d3dkmt.h mcdm_heap.h mcdm_trio.h $(TOP)/include/rknpu_mcdm.h \
                    $(TOP)/include/rknpu_escape.h $(TOP)/include/rknpu_ioctl.h \
                    $(TOP)/drivers/rknpumcdm/nmpriv.h $(TOP)/drivers/rknpumcdm/nmqueue.h \
                    $(TOP)/drivers/rknpumcdm/nmtemp.h $(TOP)/drivers/rknpumcdm/nmpage.h \
                    $(TOP)/drivers/rknpu/rknpu_clk.h | $(B)/host
	$(CC) $(HCFLAGS) -I$(TOP)/drivers/rknpumcdm -pedantic -fsanitize=address,undefined -o $@ test/mcdmtest.c

# compat/cpu_topo.h under charsiu's own cluster reader (src/sched.h)
$(B)/host/topotest: test/topotest.c compat/cpu_topo.h $(CHARSIU)/src/sched.h | $(B)/host
	$(CC) $(HCFLAGS) -I$(CHARSIU)/src -fsanitize=address,undefined -o $@ test/topotest.c

host: $(B)/host/devtest $(B)/host/charsiu_run-fake $(B)/host/rk3588_gemm_test-fake $(B)/host/escapetest \
      $(B)/host/mcdmtest $(B)/host/topotest $(B)/host/npu_cache_test-fake $(B)/host/domtest \
      $(B)/host/drvtest $(B)/host/drvtest-mcdm $(B)/host/triotest $(B)/host/trioxtest \
      $(B)/host/npu_cache_test-trio $(B)/host/npu_cut_test-fake

check: $(B)/host/devtest $(B)/host/escapetest $(B)/host/mcdmtest $(B)/host/topotest $(B)/host/npu_cache_test-fake \
       $(B)/host/domtest $(B)/host/drvtest $(B)/host/drvtest-mcdm $(B)/host/triotest $(B)/host/trioxtest \
       $(B)/host/npu_cache_test-trio $(B)/host/npu_cut_test-fake
	$(B)/host/devtest
	@# CHARSIU_DEV_STATS: the keys charsiu's device.c prints on Linux, in its order; none without it
	CHARSIU_DEV_STATS=1 $(B)/host/devtest 2>&1 | grep -Eq '^charsiu devstat os=host driver=fake dev=0 submits=[0-9]+ jobs=[0-9]+ tasks=[0-9]+ submit_us=[0-9]+ waits=[0-9]+ wait_us=[0-9]+ prep_calls=[0-9]+ prep_bytes=[0-9]+ polls=[0-9]+ poll_busy=[0-9]+ poll_us=[0-9]+ finis=[0-9]+ fini_us=[0-9]+ fini_bytes=[0-9]+ allocs=[0-9]+ alloc_bytes=[0-9]+ alloc_us=[0-9]+ '
	$(B)/host/devtest 2>&1 | grep -c 'charsiu devstat' | grep -qx 0
	$(B)/host/escapetest
	$(B)/host/mcdmtest
	$(B)/host/topotest
	RKNPU_FAKE_SOC=3588 $(B)/host/npu_cache_test-fake 1 1
	RKNPU_FAKE_SOC=3588 RKNPU_FAKE_PER_PROCESS=1 $(B)/host/npu_cache_test-fake 1 1
	$(B)/host/domtest shared
	$(B)/host/domtest per-process
	RKNPU_FAKE_SOC=3588 RKNPU_FAKE_CUT=1 $(B)/host/npu_cut_test-fake --driver mcdm --times 1 --rows 4
	RKNPU_FAKE_SOC=3588 $(B)/host/npu_cut_test-fake --driver kmdf --times 1 --rows 4 > $(B)/host/cut.txt; \
	    test $$? = 2 && grep -q 'NOTHING WAS CUT OFF' $(B)/host/cut.txt
	RKNPU_FAKE_SOC=3588 RKNPU_FAKE_CUT=2 $(B)/host/npu_cut_test-fake --driver kmdf --times 1 --rows 4 > $(B)/host/cut.txt; \
	    test $$? = 1 && grep -q 'CUT: FAILED' $(B)/host/cut.txt
	$(B)/host/drvtest
	$(B)/host/drvtest-mcdm
	$(B)/host/triotest
	@# the whole way, by Render and by MCDM_TRIO; with VidMm taking the heaps before every second or seventh job
	$(B)/host/trioxtest 2> /dev/null
	CHARSIU_MCDM_TRIO=1 $(B)/host/trioxtest 2> /dev/null
	CHARSIU_MCDM_TRIO=1 CHARSIU_MCDM_TRIO_ACCT=0 $(B)/host/trioxtest 2> /dev/null
	CHARSIU_MCDM_TRIO=1 TRIOSIM_EVICT=2 $(B)/host/trioxtest 2> /dev/null
	CHARSIU_MCDM_TRIO=1 TRIOSIM_EVICT=7 $(B)/host/trioxtest 2> /dev/null
	CHARSIU_MCDM_TRIO=1 CHARSIU_MCDM_CHAIN=1 $(B)/host/trioxtest 2> /dev/null
	CHARSIU_MCDM_CHAIN=3 TRIOSIM_EVICT=3 $(B)/host/trioxtest 2> /dev/null
	CHARSIU_MCDM_TRIO=1 $(B)/host/npu_cache_test-trio 1 1
	CHARSIU_MCDM_TRIO=1 CHARSIU_MCDM_CHAIN=2 $(B)/host/npu_cache_test-trio 1 2
	RKNPU_FAKE_SOC=3588 RKNPU_FAKE_STALE=100 $(B)/host/npu_cache_test-fake 2 1 > $(B)/host/stale.txt; \
	    test $$? = 1 && grep -q '^FAIL: ' $(B)/host/stale.txt

$(B)/host/libmcheck: test/libmcheck.c $(LIBM_SRC) | $(B)/host
	for f in $(LIBM_SRC); do \
	    $(CC) $(CFLAGS_M) -Ilibm -c $$f -o $(B)/host/$$(basename $$f .c).lo || exit 1; done
	ld -r -o $(B)/host/aor.lo $(addprefix $(B)/host/,$(notdir $(LIBM_SRC:.c=.lo)))
	objcopy --redefine-sym expf=aor_expf --redefine-sym sinf=aor_sinf --redefine-sym cosf=aor_cosf \
	        --redefine-sym powf=aor_powf $(B)/host/aor.lo $(B)/host/aor2.lo
	$(CC) -O2 -fno-builtin -o $@ test/libmcheck.c $(B)/host/aor2.lo -lm

libm-check: $(B)/host/libmcheck
	$(B)/host/libmcheck

# charsiu's own proof that its SDOT kernels give the scalar kernels' bits,
# built with the flags the Windows build uses; an SDOT CPU only
sdot-check: | $(B)/host
	$(CC) $(CFLAGS_C) $(CPPFLAGS_C) -DCHARSIU_BUILD=\"sdot-check\" -w -o $(B)/host/sdot_exact \
	    $(CHARSIU)/tests/sdot_exact.c $(LLM) $(CHARSIU)/src/device.c -lm -lpthread
	$(B)/host/sdot_exact

# ---- the Linux reference ---------------------------------------------------

# charsiu's own Makefile flags (gcc -std=c11, so no fma contraction) and its
# own device.c; static, so the board's glibc is not a variable either
LCFLAGS := -O2 -std=c11 -Wall -Wextra -I$(CHARSIU)/include -I$(CHARSIU)/third_party \
           -DCHARSIU_BUILD=\"$(COMMIT)-linux-$(PORTREV)\"

$(B)/linux/charsiu_run: $(CHARSIU)/tools/charsiu_run.c $(CHARSIU)/tools/chatcmd.c \
                        $(CHARSIU)/tools/lineedit.c $(CHARSIU)/src/vision.c $(CHARSIU)/src/image.c \
                        $(LLM) $(CHARSIU)/src/device.c | $(B)/linux
	$(CC) $(LCFLAGS) -static -o $@ $^ -lm -lpthread

$(B)/linux/charsiu_matmul: $(CHARSIU)/tools/charsiu_matmul.c $(CHARSIU)/src/job.c $(CHARSIU)/src/regcmd.c \
                           $(CHARSIU)/src/device.c | $(B)/linux
	$(CC) $(LCFLAGS) -static -o $@ $^ -lm

linux-ref: $(B)/linux/charsiu_run $(B)/linux/charsiu_matmul

$(B)/win $(B)/host $(B)/linux:
	mkdir -p $@

clean:
	rm -rf $(B)

# the way to a step table, to int8 and to the CPU, with a real small model
int4-check: $(B)/host/charsiu_run-int4
	sh test/int4test.sh $(B)/host/charsiu_run-int4 $(MODEL)

.PHONY: all win host check int4-check libm-check sdot-check linux-ref clean
