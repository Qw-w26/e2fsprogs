#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef HAVE_TIME_H
#include <time.h>
#endif
#include <unistd.h>
#include <wasmtime.h>

#include "../agent/agent_cache_manager.h"
#include "../agent/cache_manager_monitor.h"
#include "../agent/openai_agent.h"

#ifdef E2FS_AGENT_TEST

struct policy_case {
	const char *name;
	const char *source;
	int activates;
	int fails_next;
};

#define POLICY_SIGNATURE \
	"int allocate_block(unsigned long long start, " \
	"unsigned long long goal, unsigned long long free_mask)"

struct switch_attempt {
	struct e2fs_agent_policy *active, *candidate;
	pthread_barrier_t ready;
	int old_score, new_score;
	bool switched;
};

static void *switch_candidate(void *arg)
{
	struct switch_attempt *attempt = arg;

	pthread_barrier_wait(&attempt->ready);
	attempt->switched = e2fs_monitor_try_candidate(attempt->active,
				attempt->candidate, &attempt->old_score,
				&attempt->new_score);
	return NULL;
}

static bool switch_waits_for_reader(struct switch_attempt *attempt)
{
	pthread_t worker;
	struct timespec deadline;
	int status;

	if (pthread_barrier_init(&attempt->ready, NULL, 2))
		return false;
	e2fs_monitor_lock_runtime(attempt->active);
	status = pthread_create(&worker, NULL, switch_candidate, attempt);
	if (status) {
		e2fs_monitor_unlock_runtime(attempt->active);
		pthread_barrier_destroy(&attempt->ready);
		return false;
	}
	pthread_barrier_wait(&attempt->ready);
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_nsec += 100000000;
	if (deadline.tv_nsec >= 1000000000) {
		deadline.tv_nsec -= 1000000000;
		deadline.tv_sec++;
	}
	status = pthread_timedjoin_np(worker, NULL, &deadline);
	e2fs_monitor_unlock_runtime(attempt->active);
	if (status)
		pthread_join(worker, NULL);
	pthread_barrier_destroy(&attempt->ready);
	return status == ETIMEDOUT && attempt->switched &&
	       attempt->new_score > attempt->old_score;
}

static bool policy_reply_is_scoped(void)
{
	struct json_object *valid = agent_parse_json(
		"{\"files\":{\"policy.c\":\"code\"}}");
	struct json_object *extra = agent_parse_json(
		"{\"files\":{\"policy.c\":\"code\",\"notes\":null}}");
	bool result = e2fs_agent_policy_source(valid) &&
		      !e2fs_agent_policy_source(extra);

	json_object_put(valid);
	json_object_put(extra);
	return result;
}

static int test_shadow_switch(const char *directory)
{
	struct e2fs_agent_policy active = { .enabled = true };
	struct e2fs_agent_policy candidate = { .enabled = true };
	struct switch_attempt attempt = { .active = &active, .candidate = &candidate };
	struct e2fs_agent_observation obs = {
		.start = 100, .goal = 100, .free_mask = 0xf1,
		.adjacent = 0x10, .remaining = 4,
	};
	const char *first = POLICY_SIGNATURE "{ return __builtin_ctzll(free_mask); }";
	const char *better = POLICY_SIGNATURE
		"{ return (free_mask & 0xf0) == 0xf0 ? 4 : __builtin_ctzll(free_mask); }";
	struct e2fs_agent_runtime *original, *replacement;
	int i, old_score, new_score, result = 1;

	if (e2fs_monitor_init(&active, directory, directory, directory) ||
	    e2fs_agent_validate(directory, first, strlen(first), &active) ||
	    e2fs_agent_validate(directory, better, strlen(better), &candidate))
		goto out;
	original = active.runtime;
	replacement = candidate.runtime;
	for (i = 0; i < 16; i++)
		e2fs_monitor_shadow(&active, &obs, 0);
	if (!switch_waits_for_reader(&attempt) ||
	    active.runtime != replacement || candidate.runtime != original ||
	    active.switches != 1)
		goto out;
	for (i = 0; i < 16; i++)
		e2fs_monitor_shadow(&active, &obs, 4);
	if (e2fs_monitor_try_candidate(&active, &candidate, &old_score, &new_score) ||
	    active.runtime != replacement || active.switches != 1)
		goto out;
	result = 0;
out:
	e2fs_agent_close(&candidate);
	e2fs_agent_close(&active);
	return result;
}

int main(void)
{
	static const struct policy_case cases[] = {
		{ "valid", POLICY_SIGNATURE "{ return __builtin_ctzll(free_mask); }",
		  1, 0 },
		{ "unaligned free mask", POLICY_SIGNATURE
		  "{ return (free_mask & 0x800000000000000fULL) == "
		  "0x8000000000000004ULL ? 63 : -1; }", 1, 0 },
		{ "predictive policy", "int plan_block(unsigned long long start, "
		  "unsigned long long goal, unsigned long long mask, "
		  "unsigned long long adjacent, unsigned long long remaining, "
		  "unsigned long long recent) { return "
		  "64 * remaining + (goal - start); }", 1, 0 },
		{ "missing prediction", "int plan_block(unsigned long long start, "
		  "unsigned long long goal, unsigned long long mask, "
		  "unsigned long long adjacent, unsigned long long remaining, "
		  "unsigned long long recent) { return __builtin_ctzll(mask); }",
		  0, 0 },
		{ "workload features", "int plan_block(unsigned long long start, "
		  "unsigned long long goal, unsigned long long mask, "
		  "unsigned long long adjacent, unsigned long long remaining, "
		  "unsigned long long recent, unsigned long long blocks, "
		  "unsigned long long file_seq, unsigned long long file_avg, "
		  "unsigned long long small, unsigned long long large, "
		  "unsigned long long seq, unsigned long long interleaved, "
		  "unsigned long long change) { return "
		  "64 * (remaining + (change != 0)) + (goal - start); }", 1, 0 },
		{ "syntax error", POLICY_SIGNATURE "{ return ;", 0, 0 },
		{ "missing export", "int other(void) { return 1; }", 0, 0 },
		{ "wrong type", "int allocate_block(int mask) { return mask; }",
		  0, 0 },
		{ "blocked compiler directives", "#include </etc/passwd>\n",
		  0, 0 },
		{ "occupied block", POLICY_SIGNATURE "{ return 1; }", 0, 0 },
		{ "outside window", POLICY_SIGNATURE "{ return 64; }", 0, 0 },
		{ "trap", POLICY_SIGNATURE "{ __builtin_trap(); }", 0, 0 },
		{ "timeout", POLICY_SIGNATURE
		  "{ volatile int n = 0; for (;;) n = 1; }", 0, 0 },
		{ "trap after validation",
		  POLICY_SIGNATURE "{ static volatile int calls; "
		  "if (calls++) __builtin_trap(); "
		  "return __builtin_ctzll(free_mask); }", 1, 1 },
	};
	int failed = 0;
	size_t i;
	char directory[] = "./agent-policy-test.XXXXXX";

	initialize_ext2_error_table();
	if (!mkdtemp(directory))
		return 1;
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const struct policy_case *test = &cases[i];
		struct e2fs_agent_policy policy = { .enabled = true };
		int loaded = !e2fs_agent_validate(directory, test->source,
						 strlen(test->source), &policy);

		if (loaded != test->activates || policy.active != test->activates ||
		    !!policy.runtime != test->activates ||
		    ((!test->activates || test->fails_next) &&
		     e2fs_agent_smoke(&policy, 1))) {
			fprintf(stderr, "Agent test failed: %s\n", test->name);
			failed = 1;
		}
		e2fs_agent_close(&policy);
	}
	if (test_shadow_switch(directory)) {
		fprintf(stderr, "Agent shadow switch test failed\n");
		failed = 1;
	}
	if (!policy_reply_is_scoped()) {
		fprintf(stderr, "Agent accepted an out-of-scope reply\n");
		failed = 1;
	}
	if (rmdir(directory))
		failed = 1;
	return failed;
}
#endif

#define POLICY_EXPORT "allocate_block"
#define PLAN_EXPORT "plan_block"
#define POLICY_MEMORY (2 * 65536)
#define POLICY_FUEL 100000

struct e2fs_agent_runtime {
	wasm_engine_t *engine;
	wasmtime_store_t *store;
	wasmtime_func_t allocate;
	bool plans;
	size_t nargs;
};

void e2fs_agent_close(struct e2fs_agent_policy *policy)
{
	struct e2fs_agent_runtime *runtime = policy->runtime;

	e2fs_monitor_close(policy);

	if (runtime) {
		if (runtime->store)
			wasmtime_store_delete(runtime->store);
		if (runtime->engine)
			wasm_engine_delete(runtime->engine);
		free(runtime);
	}
	free(policy->source);
	memset(policy, 0, sizeof(*policy));
}

static bool failed_call(wasmtime_error_t *error, wasm_trap_t *trap)
{
	if (error)
		wasmtime_error_delete(error);
	if (trap)
		wasm_trap_delete(trap);
	return error || trap;
}

static int load_module(const char *path, struct e2fs_agent_runtime *runtime)
{
	wasmtime_module_t *module = NULL;
	wasmtime_context_t *context;
	wasmtime_instance_t instance;
	wasmtime_extern_t entry;
	wasm_functype_t *type;
	const wasm_valtype_vec_t *args, *results;
	size_t nargs = 3, i;
	wasmtime_error_t *error;
	wasm_trap_t *trap = NULL;
	wasm_config_t *config;
	wasm_byte_vec_t bytes;
	struct stat st;
	FILE *file;
	int status = -1;

	file = fopen(path, "rb");
	if (!file)
		return -1;
	if (fstat(fileno(file), &st) || st.st_size <= 0 ||
	    st.st_size > E2FS_AGENT_SOURCE_LIMIT) {
		fclose(file);
		return -1;
	}
	wasm_byte_vec_new_uninitialized(&bytes, st.st_size);
	if (!bytes.data || fread(bytes.data, 1, bytes.size, file) != bytes.size) {
		fclose(file);
		goto out;
	}
	fclose(file);
	config = wasm_config_new();
	if (!config)
		goto out;
	wasmtime_config_consume_fuel_set(config, true);
	runtime->engine = wasm_engine_new_with_config(config);
	if (!runtime->engine)
		goto out;
	error = wasmtime_module_new(runtime->engine, (const uint8_t *)bytes.data,
				    bytes.size, &module);
	if (failed_call(error, NULL))
		goto out;
	runtime->store = wasmtime_store_new(runtime->engine, NULL, NULL);
	if (!runtime->store)
		goto out;
	wasmtime_store_limiter(runtime->store, POLICY_MEMORY, 64, 1, 1, 1);
	context = wasmtime_store_context(runtime->store);
	error = wasmtime_instance_new(context, module, NULL, 0, &instance, &trap);
	if (failed_call(error, trap))
		goto out;
	if (wasmtime_instance_export_get(context, &instance, PLAN_EXPORT,
					 sizeof(PLAN_EXPORT) - 1, &entry)) {
		runtime->plans = true;
		nargs = 6;
	} else if (!wasmtime_instance_export_get(context, &instance,
						 POLICY_EXPORT,
						 sizeof(POLICY_EXPORT) - 1,
						 &entry))
		goto out;
	if (entry.kind != WASMTIME_EXTERN_FUNC)
		goto out;
	runtime->allocate = entry.of.func;
	type = wasmtime_func_type(context, &runtime->allocate);
	args = wasm_functype_params(type);
	results = wasm_functype_results(type);
	if (runtime->plans && args->size == 14)
		nargs = 14;
	if (args->size == nargs && results->size == 1 &&
	    wasm_valtype_kind(results->data[0]) == WASM_I32) {
		for (i = 0; i < nargs; i++)
			if (wasm_valtype_kind(args->data[i]) != WASM_I64)
				break;
		if (i == nargs) {
			runtime->nargs = nargs;
			status = 0;
		}
	}
	wasm_functype_delete(type);
out:
	if (module)
		wasmtime_module_delete(module);
	wasm_byte_vec_delete(&bytes);
	return status;
}

static int run_compiler(int source, const char *directory)
{
	pid_t pid, waited;
	int status;

	pid = fork();
	if (pid < 0)
		return -1;
	if (!pid) {
		const struct rlimit cores = { 0, 0 };
		const struct rlimit file_size = { 1024 * 1024, 1024 * 1024 };
		char *const arguments[] = {
			"timeout", "-k", "1s", "5s", "clang",
			"--target=wasm32", "-fuse-ld=lld", "-std=c99", "-O2",
			"-ffreestanding", "-nostdinc", "-nostdlib",
			"-Werror=implicit-function-declaration",
			"-Wl,--no-entry,--export-if-defined=" POLICY_EXPORT,
			"-Wl,--export-if-defined=" PLAN_EXPORT,
			"-x", "c", "-", "-o", "policy.wasm", NULL
		};
		char *const environment[] = {
			"PATH=/usr/bin:/bin", "TMPDIR=.", "LC_ALL=C", NULL
		};

		if (setrlimit(RLIMIT_CORE, &cores) ||
		    setrlimit(RLIMIT_FSIZE, &file_size) ||
		    dup2(source, STDIN_FILENO) < 0 || chdir(directory))
			_exit(127);
		execve("/usr/bin/timeout", arguments, environment);
		_exit(127);
	}

	do {
		waited = waitpid(pid, &status, 0);
	} while (waited < 0 && errno == EINTR);
	return waited == pid && WIFEXITED(status) && !WEXITSTATUS(status) ?
		0 : -1;
}

static int compile_policy(const char *workspace, const char *source,
			  size_t length, struct e2fs_agent_policy *policy)
{
	char *directory = NULL, *path = NULL;
	int fd = -1, status = -1;
	ssize_t count;

	/* Feed freestanding C to Clang without file directives or assembly. */
	if (!length || length > E2FS_AGENT_SOURCE_LIMIT ||
	    strlen(source) != length || strpbrk(source, "#\\") ||
	    strstr(source, "%:") || strstr(source, "?" "?") ||
	    strstr(source, "asm") || strstr(source, "_Pragma"))
		return -1;
	if (asprintf(&directory, "%s/.agent-build.XXXXXX", workspace) < 0)
		return -1;
	if (!mkdtemp(directory))
		goto out;
	if (asprintf(&path, "%s/policy.wasm", directory) < 0)
		goto cleanup;
	fd = memfd_create("agent-policy", MFD_CLOEXEC);
	if (fd < 0)
		goto cleanup;
	do {
		count = write(fd, source, length);
	} while (count < 0 && errno == EINTR);
	if (count != (ssize_t)length || lseek(fd, 0, SEEK_SET) ||
	    run_compiler(fd, directory))
		goto cleanup;
	policy->runtime = calloc(1, sizeof(*policy->runtime));
	if (!policy->runtime || load_module(path, policy->runtime))
		goto cleanup;
	policy->active = true;
	status = 0;
cleanup:
	if (fd >= 0)
		close(fd);
	if (path)
		unlink(path);
	rmdir(directory);
out:
	free(path);
	free(directory);
	return status;
}

int e2fs_agent_validate(const char *workspace, const char *source, size_t length,
			struct e2fs_agent_policy *policy)
{
	struct e2fs_agent_policy candidate = { .enabled = true };

	if (compile_policy(workspace, source, length, &candidate) ||
	    e2fs_agent_smoke(&candidate, 0)) {
		e2fs_agent_close(&candidate);
		return -1;
	}
	policy->runtime = candidate.runtime;
	policy->active = true;
	return 0;
}

bool e2fs_agent_plans(struct e2fs_agent_runtime *runtime)
{
	return runtime->plans;
}

int e2fs_agent_choose(struct e2fs_agent_runtime *runtime,
		      const struct e2fs_agent_observation *observation,
		      unsigned int *prediction)
{
	wasmtime_context_t *context = wasmtime_store_context(runtime->store);
	wasmtime_val_t args[] = {
		{ .kind = WASMTIME_I64, .of.i64 = observation->start },
		{ .kind = WASMTIME_I64, .of.i64 = observation->goal },
		{ .kind = WASMTIME_I64, .of.i64 = observation->free_mask },
		{ .kind = WASMTIME_I64, .of.i64 = observation->adjacent },
		{ .kind = WASMTIME_I64, .of.i64 = observation->remaining },
		{ .kind = WASMTIME_I64, .of.i64 = observation->recent },
		{ .kind = WASMTIME_I64, .of.i64 = observation->file_blocks },
		{ .kind = WASMTIME_I64, .of.i64 = observation->file_sequential },
		{ .kind = WASMTIME_I64, .of.i64 = observation->file_average },
		{ .kind = WASMTIME_I64, .of.i64 = observation->small },
		{ .kind = WASMTIME_I64, .of.i64 = observation->large },
		{ .kind = WASMTIME_I64, .of.i64 = observation->sequential },
		{ .kind = WASMTIME_I64, .of.i64 = observation->interleaved },
		{ .kind = WASMTIME_I64, .of.i64 = observation->change },
	};
	wasmtime_val_t result;
	wasmtime_error_t *error;
	wasm_trap_t *trap = NULL;
	int value;

	*prediction = 0;
	if (failed_call(wasmtime_context_set_fuel(context, POLICY_FUEL), NULL))
		return -1;
	error = wasmtime_func_call(context, &runtime->allocate, args,
				   runtime->nargs, &result, 1, &trap);
	if (failed_call(error, trap))
		return -1;
	value = result.of.i32;
	if (!runtime->plans)
		return value;
	if (value < E2FS_AGENT_WINDOW ||
	    value >= (E2FS_AGENT_WINDOW + 1) * E2FS_AGENT_WINDOW)
		return -1;
	*prediction = value / E2FS_AGENT_WINDOW;
	return value % E2FS_AGENT_WINDOW;
}
