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
