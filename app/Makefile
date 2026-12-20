#---------------------------------------------------------------------------------
# Ounce2NX — devkitA64 + libnx build of the game front end:
#   FRONT=game      o2n-game.nso + .npdm: the runtime that every game's installed
#                   title runs (scripts/pack-game.py packs it per game)
# The settings app (Ounce2NX.nro) is a CMake build: scripts/build-settings.sh.
#---------------------------------------------------------------------------------
.SUFFIXES:

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

FRONT       ?= game
INCLUDES    := ../include
DATA        :=
APP_AUTHOR  := Ounce2NX contributors
APP_VERSION := 0.1.6.3
NO_ICON     := 1

ifeq ($(FRONT),game)
TARGET      := o2n-game
BUILD       := build/game
SOURCES     := ../src/game ../src/runtime ../src/common
# Template; scripts/pack-game.py writes each game's npdm with its title ID.
CONFIG_JSON := ../config/game.npdm.json
APP_TITLE   := Ounce2NX game runtime
# Lazy memory's exception entry runs before libnx's (src/runtime/commit_asm.s).
# The GPU command submission ioctl is wrapped to ask again while the driver
# is busy, as the Switch 1 SDK does, and to keep the driver's result of a
# refused submission (src/runtime/nvn_dk.c), which deko3d does not report.
# The append of a submission entry is wrapped to hand the driver at most
# KICK_ENTRIES at a time (nvn_dk.c), not libnx's 2040.
# deko3d's memory block destroy is wrapped to note the GPU range that goes,
# for the GPU fault report (nvn_dk.c).
# The default display open is wrapped to keep libnx's display: vi opens a
# display once per client, and the game's vsync event needs it (gfx_service.c).
# deko3d's 2D engine blit is wrapped to give it an image's true width
# (third_party/deko3d/o2n_dk_blit.cpp).
DK_BLIT2D     := _ZN2dk6detail12Blit2DEngineEPNS0_6CmdBufERKNS0_9ImageInfoES5_RKNS0_10BlitParamsEiijj
FRONT_LDFLAGS := -Wl,--wrap=__libnx_exception_entry -Wl,--wrap=nvioctlChannel_KickoffPb \
                 -Wl,--wrap=nvGpuChannelAppendEntry \
                 -Wl,--wrap=dkMemBlockDestroy -Wl,--wrap=viOpenDisplay -Wl,--wrap=$(DK_BLIT2D)
# GLSL compiled for Maxwell with uam and embedded (*_vsh.glsl vertex,
# *_fsh.glsl fragment, *_gsh.glsl geometry, *_csh.glsl compute): the
# graphics self-test's own shaders.
SHADERS     := ../src/runtime/shaders
# libvpx's decoder subset, built below as a static library of its own.
FRONT_LIBS  := -lo2nvpx -ldeko3d -lm
else
$(error FRONT must be game; the settings app is scripts/build-settings.sh)
endif

ARCH        := -march=armv8-a -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS      := -g -Wall -Wextra -Wno-unused-parameter -O2 \
               -ffunction-sections -fdata-sections -std=gnu11 \
               -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 \
               $(ARCH) $(DEFINES)
CFLAGS      += $(INCLUDE) -D__SWITCH__
ifneq ($(wildcard $(abspath $(TOPDIR)/../external/bin/o2n-uam)),)
CFLAGS      += -DO2N_UAM_PATCHED=1
endif
CXXFLAGS    := $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS     := -g $(ARCH)
LDFLAGS     = -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) \
              -Wl,-Map,$(notdir $*.map) $(FRONT_LDFLAGS)

LIBS        := $(FRONT_LIBS) -lnx
LIBDIRS     := $(PORTLIBS) $(LIBNX)

ifeq ($(O2N_INNER),)
#---------------------------------------------------------------------------------
export OUTPUT       := $(CURDIR)/../build/$(TARGET)
export TOPDIR       := $(CURDIR)
export VPATH        := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
                       $(foreach dir,$(DATA),$(CURDIR)/$(dir)) \
                       $(foreach dir,$(SHADERS),$(CURDIR)/$(dir))
export DEPSDIR      := $(CURDIR)/$(BUILD)

CFILES      := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES    := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES      := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES    := $(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))
GLSLFILES   := $(foreach dir,$(SHADERS),$(notdir $(wildcard $(dir)/*.glsl)))
BINFILES    += $(GLSLFILES:.glsl=.dksh)
# The upscaler passes' tone-mapped variants (o2n/upscale.h): each
# up*_fsh.glsl again with O2N_TM defined, as up*tm_fsh (rule below).
BINFILES    += $(patsubst %_fsh.glsl,%tm_fsh.dksh,$(filter up%_fsh.glsl,$(GLSLFILES)))

ifeq ($(strip $(CPPFILES)),)
    export LD := $(CC)
else
    export LD := $(CXX)
endif

export OFILES_BIN  := $(addsuffix .o,$(BINFILES))
export OFILES_SRC  := $(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES      := $(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN  := $(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE     := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
                      $(foreach dir,$(LIBDIRS),-I$(dir)/include) \
                      -I$(CURDIR)/$(BUILD)
export LIBPATHS    := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)

ifeq ($(FRONT),game)
export APP_JSON    := $(TOPDIR)/$(CONFIG_JSON)
endif
export NROFLAGS    += --nacp=$(OUTPUT).nacp
export FRONT

.PHONY: $(BUILD) clean all

all: $(BUILD)

# The runtime holds no commit name: its log names the build by its linker
# build ID (the NSO's module ID). A commit that leaves the runtime's code
# alone then leaves its bytes alone, and the desktop app asks for no title
# rebuild. scripts/runtime-build-id.sh lists each build ID with its commit.
$(BUILD):
	@mkdir -p $@ $(dir $(OUTPUT))
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile FRONT=$(FRONT) O2N_INNER=1
ifeq ($(FRONT),game)
	@$(CURDIR)/../scripts/runtime-build-id.sh $(OUTPUT).nso
endif

clean:
	@echo clean ...
	@rm -rf $(BUILD) $(OUTPUT).nro $(OUTPUT).nso $(OUTPUT).npdm \
	        $(OUTPUT).nacp $(OUTPUT).pfs0 $(OUTPUT).elf

else
#---------------------------------------------------------------------------------
.PHONY: all

DEPENDS := $(OFILES:.o=.d)

ifeq ($(FRONT),game)
all: $(OUTPUT).nso $(OUTPUT).npdm
$(OUTPUT).nso:  $(OUTPUT).elf
else
all: $(OUTPUT).nro
$(OUTPUT).nro:  $(OUTPUT).elf $(OUTPUT).nacp
endif
$(OUTPUT).elf:  $(OFILES)

$(OFILES_SRC): $(HFILES_BIN)

# Code that runs on game threads (SVC gate, IPC trace, crash handler and the
# helpers they call) must not touch SIMD/FP registers or call newlib. The RomFS
# builder in romfs.o calls newlib, but only on the launcher thread at boot;
# its span lookup runs on game threads.
GAME_THREAD_OBJS := gate.o ipc.o iface.o gfx.o crash.o log.o util.o romfs.o romfs_io.o dlc.o \
                    commit.o nvn_cmd.o s2only.o gamelog.o zerofill.o spinsleep.o spinlook.o \
                    heapfree.o freedrop.o freekeep.o
$(GAME_THREAD_OBJS): CFLAGS += -mgeneral-regs-only -fno-tree-loop-distribute-patterns
# The NVN entry points (nvn.o, with the format table) run on game threads too,
# but take floats, so they keep FP registers. They call no libnx or newlib
# function other than memcpy/memset. The movie
# decoder's methods (movie.o, with the protocol core and the picture
# conversion, which uses NEON) likewise, and so do nn::codec's decoder entry
# points (vdec.o, with their protocol core).
nvn.o nvn_fmt.o nvn_vmap.o movie.o movie_core.o yuv.o vdec.o vdec_core.o: CFLAGS += -fno-tree-loop-distribute-patterns
# Graphics hooks log their caller's backtrace from their own frame record.
gfx.o: CFLAGS += -fno-omit-frame-pointer

ifeq ($(FRONT),game)
# libvpx (third_party/libvpx: upstream's VP8 / VP9 decoder subset, unmodified),
# as libo2nvpx.a. Upstream code: its warnings are off and so are its
# assertions. vpx_thread.c is left out: movie_vpx.c defines libvpx's worker
# interface on libnx threads (and newlib's unistd.h declares a sync() that
# clashes with that file's). vpx_mem.c's malloc / free become movie_vpx.c's
# o2n_vpx_malloc / o2n_vpx_free, which take big blocks from the GPU arena.
VPX_DIR    := $(TOPDIR)/../third_party/libvpx
VPX_SRC    := $(filter-out $(VPX_DIR)/vpx_util/vpx_thread.c,$(sort $(shell find $(VPX_DIR) -name '*.c')))
VPX_OBJ    := $(patsubst $(VPX_DIR)/%.c,vpx/%.o,$(VPX_SRC))
VPX_CFLAGS := -O2 $(ARCH) -ffunction-sections -fdata-sections -D__SWITCH__ -DNDEBUG -w \
              -I$(VPX_DIR) -I$(VPX_DIR)/config $(foreach dir,$(LIBDIRS),-I$(dir)/include)
vpx/vpx_mem/vpx_mem.o: VPX_CFLAGS += -Dmalloc=o2n_vpx_malloc -Dfree=o2n_vpx_free
vpx/%.o: $(VPX_DIR)/%.c
	@mkdir -p $(dir $@)
	@$(CC) $(VPX_CFLAGS) -MMD -MP -c $< -o $@
libo2nvpx.a: $(VPX_OBJ)
	@echo $(notdir $@)
	@rm -f $@
	@$(AR) rcs $@ $^
$(OUTPUT).elf: libo2nvpx.a
LIBPATHS   += -L$(CURDIR)
movie_vpx.o vdec_vpx.o: CFLAGS += -I$(VPX_DIR) -I$(VPX_DIR)/config
-include $(VPX_OBJ:.o=.d)

# deko3d 0.5.0's command buffer (third_party/deko3d, upstream's file) with
# o2n-deko3d.patch applied here (its clear fix), built with the flags of
# deko3d's release build. Linked ahead of -ldeko3d, it replaces the
# library's dk_cmdbuf.o (it defines all of that member's symbols).
DK_DIR      := $(TOPDIR)/../third_party/deko3d
DK_CXXFLAGS := -g -Wall -ffunction-sections -fdata-sections -O2 $(ARCH) \
               -fpredictive-commoning -fgcse-after-reload -ftree-loop-distribution \
               -ftree-loop-distribute-patterns -ftree-vectorize -floop-interchange \
               -fsplit-paths -fvect-cost-model=cheap -ftree-partial-pre \
               -DNDEBUG=1 -D__SWITCH__ -D__DK_INTERNAL__ -fno-rtti -fno-exceptions \
               -std=gnu++17 -I$(DK_DIR)/source $(foreach dir,$(LIBDIRS),-I$(dir)/include)
o2n_dk_cmdbuf.cpp: $(DK_DIR)/source/dk_cmdbuf.cpp $(DK_DIR)/o2n-deko3d.patch
	@echo o2n-deko3d.patch
	@patch -s --fuzz=0 --no-backup-if-mismatch -r - -o $@ $< $(DK_DIR)/o2n-deko3d.patch
o2n_dk_cmdbuf.o: o2n_dk_cmdbuf.cpp
	@echo $(notdir $<)
	@$(CXX) $(DK_CXXFLAGS) -MMD -MP -c $< -o $@
OFILES      += o2n_dk_cmdbuf.o
$(OUTPUT).elf: o2n_dk_cmdbuf.o
-include o2n_dk_cmdbuf.d
# deko3d's zcull size (maxwell/gpu_3d_zcull.cpp, the library's
# gpu_3d_zcull.o: one function) with o2n-deko3d-zcull.patch: the layer size
# in 16 bits, as Switch 1 NVN writes it.
o2n_dk_zcull.cpp: $(DK_DIR)/source/maxwell/gpu_3d_zcull.cpp $(DK_DIR)/o2n-deko3d-zcull.patch
	@echo o2n-deko3d-zcull.patch
	@patch -s --fuzz=0 --no-backup-if-mismatch -r - -o $@ $< $(DK_DIR)/o2n-deko3d-zcull.patch
o2n_dk_zcull.o: o2n_dk_zcull.cpp
	@echo $(notdir $<)
	@$(CXX) $(DK_CXXFLAGS) -I$(DK_DIR)/source/maxwell -MMD -MP -c $< -o $@
OFILES      += o2n_dk_zcull.o
$(OUTPUT).elf: o2n_dk_zcull.o
-include o2n_dk_zcull.d
# deko3d's 2D engine blit with an image's true width (o2n_dk_blit.cpp, our
# wrapper of the library's dk::detail::Blit2DEngine).
o2n_dk_blit.o: $(DK_DIR)/o2n_dk_blit.cpp
	@echo $(notdir $<)
	@$(CXX) $(DK_CXXFLAGS) -I$(DK_DIR)/source/maxwell -MMD -MP -c $< -o $@
OFILES      += o2n_dk_blit.o
$(OUTPUT).elf: o2n_dk_blit.o
-include o2n_dk_blit.d
# A queue fence's GPU semaphore (o2n_dk_fence.cpp, our own reader): the
# service thread hands it to game threads that wait for a sync.
o2n_dk_fence.o: $(DK_DIR)/o2n_dk_fence.cpp
	@echo $(notdir $<)
	@$(CXX) $(DK_CXXFLAGS) -MMD -MP -c $< -o $@
OFILES      += o2n_dk_fence.o
$(OUTPUT).elf: o2n_dk_fence.o
-include o2n_dk_fence.d
endif

%.bin.o %_bin.h : %.bin
	@echo $(notdir $<)
	@$(bin2o)

# The present upscalers' shaders (up*.glsl) are compiled with Ounce2NX's
# uam (make shader-tools) when it is built: the stock uam dual-issues
# texture instructions as the second of a pair, which miscompiles
# texture-heavy shaders (docs/building.md). The runtime turns the upscalers
# off when built without it (O2N_UAM_PATCHED). The self-test and bench
# shaders keep the stock uam they were checked with on the console.
O2N_UAM := $(abspath $(TOPDIR)/../external/bin/o2n-uam)
UAM := $(DEVKITPRO)/tools/bin/uam
up%.dksh: UAM := $(if $(wildcard $(O2N_UAM)),$(O2N_UAM),$(DEVKITPRO)/tools/bin/uam)
# The bench's hardware pass-through geometry shaders (benchfast*) need it
# for their "#pragma o2n_gs_passthrough": built by the stock uam they are
# plain shaders, and the bench leaves them out (nvn_bench.c).
benchfast%.dksh: UAM := $(if $(wildcard $(O2N_UAM)),$(O2N_UAM),$(DEVKITPRO)/tools/bin/uam)
# Which uam that is ("o2n" or "stock") stays in the file uam-kind, written
# only when it changes. The upscaler shaders and nvn_upscale.o (the one user
# of O2N_UAM_PATCHED) depend on it: Ounce2NX's uam built after a first make
# rebuilds them at the next make. (Read and written with the shell: make
# 3.81, macOS's, has no $(file).)
O2N_UAM_KIND := $(if $(wildcard $(O2N_UAM)),o2n,stock)
ifneq ($(shell cat uam-kind 2>/dev/null),$(O2N_UAM_KIND))
$(shell printf '%s\n' $(O2N_UAM_KIND) > uam-kind)
endif
ifeq ($(O2N_UAM_KIND),stock)
$(info Ounce2NX's uam is not built (make shader-tools): this runtime keeps its present upscalers off)
endif
UP_DKSH := $(patsubst %.glsl,%.dksh,$(notdir $(wildcard $(TOPDIR)/../src/runtime/shaders/up*.glsl)))
UP_DKSH += $(patsubst %_fsh.glsl,%tm_fsh.dksh,$(notdir $(wildcard $(TOPDIR)/../src/runtime/shaders/up*_fsh.glsl)))
$(UP_DKSH) nvn_upscale.o: uam-kind
# The benchfast shaders also depend on that uam itself: what they test is
# the module it writes (the header and the attribute skip mask), so a uam
# built again (make shader-tools) compiles them again.
$(patsubst %.glsl,%.dksh,$(notdir $(wildcard $(TOPDIR)/../src/runtime/shaders/benchfast*.glsl))): uam-kind $(wildcard $(O2N_UAM))
# A tone-mapped variant's source: the pass's, with O2N_TM defined after
# its #version line. Kept in the build folder.
.PRECIOUS: %tm_fsh.glsl
%tm_fsh.glsl: %_fsh.glsl
	@{ head -n 1 $<; echo '#define O2N_TM'; tail -n +2 $<; } > $@
%_vsh.dksh: %_vsh.glsl
	@echo $(notdir $<)
	@$(UAM) -s vert -o $@ $<
%_fsh.dksh: %_fsh.glsl
	@echo $(notdir $<)
	@$(UAM) -s frag -o $@ $<
%_gsh.dksh: %_gsh.glsl
	@echo $(notdir $<)
	@$(UAM) -s geom -o $@ $<
%_csh.dksh: %_csh.glsl
	@echo $(notdir $<)
	@$(UAM) -s comp -o $@ $<
%.dksh.o %_dksh.h : %.dksh
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPENDS)

endif
