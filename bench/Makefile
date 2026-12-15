# Run from an e2fsprogs source tree after configuring the VPATH build.
builddir ?= ../build
PKG_CONFIG ?= pkg-config
agent_sources = ../FSAgent/agent/openai_agent.c \
	../FSAgent/agent/openai_agent/adapter.c
user_agent_sources = ../Agent/openai_agent.c ../Agent/api.c \
	../Agent/openai_agent/adapter.c

CPPFLAGS += -I$(builddir)/lib -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64

.PHONY: all
all: $(builddir)/e2fs-agent-bench $(builddir)/e2fs-user-agent $(builddir)/e2fs-agent-workloads $(builddir)/e2fs-user-agent-demo

$(builddir)/e2fs-agent-bench: end_to_end.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) -o $@

$(builddir)/e2fs-user-agent: $(user_agent_sources) $(agent_sources) \
		../Agent/api.h ../FSAgent/agent/openai_agent.h
	$(CC) $(CPPFLAGS) $(CFLAGS) \
		$(shell $(PKG_CONFIG) --cflags libcurl json-c yaml-0.1) \
		$(user_agent_sources) $(agent_sources) $(LDFLAGS) \
		$(shell $(PKG_CONFIG) --libs libcurl json-c yaml-0.1) -o $@

$(builddir)/e2fs-agent-workloads: workloads.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $< $(LDFLAGS) -o $@

$(builddir)/e2fs-user-agent-demo: ../Agent/demo/filesystem_agent.c \
		../Agent/api.c ../Agent/openai_agent/adapter.c $(agent_sources) \
		../Agent/api.h ../FSAgent/agent/openai_agent.h
	$(CC) $(CPPFLAGS) $(CFLAGS) \
		$(shell $(PKG_CONFIG) --cflags libcurl json-c yaml-0.1) \
		$(filter %.c,$^) $(LDFLAGS) \
		$(shell $(PKG_CONFIG) --libs libcurl json-c yaml-0.1) -o $@
