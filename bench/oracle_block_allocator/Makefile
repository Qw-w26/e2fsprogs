ifeq ($(BENCH_FUSE_VARIANT),)
# Configure and build e2fsprogs in a separate directory first.
builddir ?= ../../build
CPPFLAGS += -I$(builddir)/lib -I../../lib
CPPFLAGS += -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu99 -Wall -Wextra

programs = chopper_adapter extent_metrics workload_trace \
	aging_allocation mixed_lifetime dynamic_allocation
targets = $(addprefix $(builddir)/oracle2-,$(programs))
ext2fs_libs = $(builddir)/lib/libext2fs.a $(builddir)/lib/libcom_err.a

.PHONY: all
all: $(targets)

$(builddir)/oracle2-extent_metrics: extent_metrics.c $(ext2fs_libs)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(builddir)/oracle2-%: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $< $(LDLIBS) -o $@

bench_src := $(abspath .)
bench_build := $(abspath $(builddir))
.PHONY: adaptive-fuse
adaptive-fuse:
	$(MAKE) -C $(bench_build)/fuse4fs -f Makefile \
		-f $(bench_src)/Makefile BENCH_FUSE_VARIANT=$(bench_src) \
		FUSE4FS_AGENT=1 $(bench_build)/oracle24/fuse4fs/fuse4fs
else
# Loaded after the configured fuse4fs Makefile so the same FUSE objects and
# libraries are used for both the original Agent and the experimental binary.
bench_variant := $(abspath ../oracle24/fuse4fs/fuse4fs)
$(bench_variant): $(BENCH_FUSE_VARIANT)/Makefile $(FUSE4FS_OBJS) oracle24-agent.o $(DEPLIBS) \
		$(DEPLIBBLKID) $(DEPLIBUUID) $(LIBEXT2FS) $(DEPLIBS_E2P)
	$(Q) mkdir -p $(@D)
	$(Q) $(CC) $(ALL_LDFLAGS) -Wl,--wrap=e2fs_agent_load \
		-Wl,--wrap=e2fs_agent_choose -Wl,--wrap=e2fs_monitor_operation \
		-Wl,--wrap=e2fs_agent_generate \
		-o $@ $(FUSE4FS_OBJS) oracle24-agent.o $(LIBS) \
		$(LIBFUSE) $(LIBBLKID) $(LIBUUID) $(LIBEXT2FS) $(LIBINTL) \
		$(CLOCK_GETTIME_LIB) $(SYSLIBS) $(LIBS_E2P) $(agent_libs)
	$(Q) ln -sf ../oracle2-workload_trace ../oracle24/oracle2-workload_trace
	$(Q) ln -sf ../oracle2-extent_metrics ../oracle24/oracle2-extent_metrics
	$(Q) ln -sfn ../e2fsck ../oracle24/e2fsck

oracle24-agent.o: $(BENCH_FUSE_VARIANT)/agent_experiment.c \
		$(agent_dir)/agent_cache_manager.h $(agent_dir)/cache_manager_monitor.h
	$(Q) $(CC) -c $(ALL_CFLAGS) $(agent_cflags) -I$(agent_dir) $< -o $@
endif
