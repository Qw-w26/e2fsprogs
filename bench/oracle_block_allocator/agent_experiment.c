#include "config.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_TIME_H
#include <time.h>
#endif

#include "agent_cache_manager.h"
#include "cache_manager_monitor.h"

#define SAMPLE_COUNT 64
#define MIN_DIFFERENT 8
#define STREAM_BLOCKS 8

struct score {
	unsigned int shortfall, disconnected, distance;
};

static struct {
	struct e2fs_agent_runtime *bootstrap;
	struct score current, candidate;
	uint64_t epoch;
	unsigned int samples, differences;
	unsigned int small, large, sequential, interleaved;
	bool scoring, nearby, adapt, streaming, trace, verify;
} experiment;

int __real_e2fs_agent_load(ext2_filsys fs, const char *config,
			   const char *prompt, const char *workspace,
			   struct e2fs_agent_policy *policy);
int __wrap_e2fs_agent_load(ext2_filsys fs, const char *config,
			   const char *prompt, const char *workspace,
			   struct e2fs_agent_policy *policy);
int __real_e2fs_agent_choose(struct e2fs_agent_runtime *runtime,
			     const struct e2fs_agent_observation *obs,
			     unsigned int *prediction);
int __wrap_e2fs_agent_choose(struct e2fs_agent_runtime *runtime,
			     const struct e2fs_agent_observation *obs,
			     unsigned int *prediction);
void __real_e2fs_monitor_operation(struct e2fs_agent_policy *policy,
				    ext2_filsys fs);
void __wrap_e2fs_monitor_operation(struct e2fs_agent_policy *policy,
				    ext2_filsys fs);
int __real_e2fs_agent_generate(struct json_object *input, const char *config,
			       const char *prompt, const char *workspace,
			       struct e2fs_agent_policy *policy);
int __wrap_e2fs_agent_generate(struct json_object *input, const char *config,
			       const char *prompt, const char *workspace,
			       struct e2fs_agent_policy *policy);

static uint64_t clock_ns(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now))
		return 0;
	return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

int __wrap_e2fs_agent_generate(struct json_object *input, const char *config,
			       const char *prompt, const char *workspace,
			       struct e2fs_agent_policy *policy)
{
	uint64_t start = experiment.trace ? clock_ns() : 0;
	int status = __real_e2fs_agent_generate(input, config, prompt, workspace,
						 policy);

	if (start)
		fprintf(stderr, "allocation_agent_json {"
			"\"kind\":\"model_generation\",\"time_ns\":%" PRIu64 ","
			"\"elapsed_ns\":%" PRIu64 ",\"status\":%d}\n",
			start, clock_ns() - start, status);
	return status;
}

int __wrap_e2fs_agent_load(ext2_filsys fs, const char *config,
			   const char *prompt, const char *workspace,
			   struct e2fs_agent_policy *policy)
{
	const char *mode = getenv("E2FS_BENCH_AGENT_MODE");
	int status = __real_e2fs_agent_load(fs, config, prompt, workspace,
					     policy);

	if (status > 0) {
		experiment.bootstrap = policy->runtime;
		experiment.adapt = !mode ||
			(strcmp(mode, "native") && strcmp(mode, "continuity"));
		experiment.streaming = !mode || !strcmp(mode, "streaming") ||
			!strcmp(mode, "continuity");
		experiment.trace = getenv("E2FS_BENCH_AGENT_TRACE") != NULL;
		experiment.verify = getenv("E2FS_BENCH_AGENT_VERIFY") != NULL;
	}
	return status;
}

static unsigned int run_length(uint64_t mask)
{
	return mask == UINT64_MAX ? 64 : __builtin_ctzll(~mask);
}

static unsigned int distance(const struct e2fs_agent_observation *obs,
			     unsigned int offset)
{
	blk64_t block = obs->start + offset;

	return block > obs->goal ? block - obs->goal : obs->goal - block;
}

static unsigned int bootstrap(const struct e2fs_agent_observation *obs)
{
	uint64_t mask = obs->free_mask, offsets;
	unsigned int best = 0, offset, run;
	int score, best_score = -1;

	offsets = mask & (~(mask << 1) | obs->adjacent);
	while (offsets) {
		offset = __builtin_ctzll(offsets);
		offsets &= offsets - 1;
		run = run_length(mask >> offset);
		score = run >= obs->remaining ? 10000 - 100 * run : 100 * run;
		if (run >= obs->remaining && ((obs->adjacent >> offset) & 1))
			score += 10000;
		score -= distance(obs, offset);
		if (score > best_score) {
			best = offset;
			best_score = score;
		}
	}
	return best;
}

static struct score measure(const struct e2fs_agent_observation *obs,
			    unsigned int offset)
{
	struct score result;
	unsigned int run = run_length(obs->free_mask >> offset);

	result.shortfall = run < obs->remaining ? obs->remaining - run : 0;
	result.disconnected = obs->file_blocks && !(obs->adjacent >> offset & 1);
	result.distance = distance(obs, offset);
	return result;
}

static bool better(struct score left, struct score right)
{
	if (left.shortfall != right.shortfall)
		return left.shortfall < right.shortfall;
	if (left.disconnected != right.disconnected)
		return left.disconnected < right.disconnected;
	return left.distance < right.distance;
}

static unsigned int nearby(const struct e2fs_agent_observation *obs,
			   unsigned int initial)
{
	uint64_t mask = obs->free_mask, offsets;
	unsigned int offset, best = initial;
	struct score score, best_score = measure(obs, best);

	/* Include the goal when it lies inside a free run. */
	offsets = mask & (~(mask << 1) | obs->adjacent);
	if (obs->goal >= obs->start && obs->goal - obs->start < 64)
		offsets |= mask & (UINT64_C(1) << (obs->goal - obs->start));
	while (offsets) {
		offset = __builtin_ctzll(offsets);
		offsets &= offsets - 1;
		score = measure(obs, offset);
		if (better(score, best_score)) {
			best = offset;
			best_score = score;
		}
	}
	return best;
}

static void accumulate(struct score *total, struct score sample)
{
	total->shortfall += sample.shortfall;
	total->disconnected += sample.disconnected;
	total->distance += sample.distance;
}

int __wrap_e2fs_agent_choose(struct e2fs_agent_runtime *runtime,
			     const struct e2fs_agent_observation *obs,
			     unsigned int *prediction)
{
	unsigned int initial, alternative, wasm_prediction;

	if (runtime != experiment.bootstrap || experiment.scoring)
		return __real_e2fs_agent_choose(runtime, obs, prediction);
	initial = bootstrap(obs);
	*prediction = obs->remaining;
	if (experiment.verify &&
	    (__real_e2fs_agent_choose(runtime, obs, &wasm_prediction) !=
	     (int)initial || wasm_prediction != *prediction)) {
		fputs("Native bootstrap differs from WASM\n", stderr);
		abort();
	}
	/* Preserve ext2fs's continuation goal on large files and writes. */
	if (experiment.streaming &&
	    (obs->remaining >= STREAM_BLOCKS || obs->file_blocks >= STREAM_BLOCKS) &&
	    obs->goal >= obs->start && obs->goal - obs->start < 64 &&
	    (obs->free_mask & (UINT64_C(1) << (obs->goal - obs->start))))
		return obs->goal - obs->start;
	if (!experiment.adapt || !experiment.epoch)
		return initial;
	if (experiment.samples >= SAMPLE_COUNT && !experiment.nearby)
		return initial;
	alternative = nearby(obs, initial);
	if (experiment.samples < SAMPLE_COUNT) {
		accumulate(&experiment.current, measure(obs, initial));
		accumulate(&experiment.candidate, measure(obs, alternative));
		experiment.differences += initial != alternative;
		experiment.samples++;
		experiment.small = obs->small;
		experiment.large = obs->large;
		experiment.sequential = obs->sequential;
		experiment.interleaved = obs->interleaved;
	}
	return experiment.nearby ? alternative : initial;
}

static void review(struct e2fs_agent_policy *policy)
{
	const struct score *current = &experiment.current;
	const struct score *candidate = &experiment.candidate;
	bool accepted;

	/* Protect contiguous coverage and existing-file continuity first. */
	accepted = !experiment.nearby && experiment.differences >= MIN_DIFFERENT &&
		candidate->shortfall <= current->shortfall &&
		candidate->disconnected <= current->disconnected &&
		(better(*candidate, *current) &&
		 (candidate->shortfall < current->shortfall ||
		  candidate->disconnected < current->disconnected ||
		  candidate->distance + experiment.differences <= current->distance));
	if (experiment.streaming &&
	    candidate->shortfall == current->shortfall &&
	    candidate->disconnected == current->disconnected &&
	    (current->shortfall || current->disconnected))
		accepted = false;
	if (accepted)
		experiment.nearby = true;
	if (experiment.trace)
		fprintf(stderr, "allocation_agent_json {"
			"\"kind\":\"native_decision\",\"id\":%" PRIu64 ","
			"\"ops\":%" PRIu64 ",\"samples\":%u,\"different\":%u,"
			"\"time_ns\":%" PRIu64 ",\"features_pct\":[%u,%u,%u,%u],"
			"\"current\":\"%s\",\"candidate\":\"nearby\","
			"\"baseline\":[%u,%u,%u],\"nearby\":[%u,%u,%u],"
			"\"accepted\":%d}\n",
			experiment.epoch, e2fs_monitor_operations(policy),
			experiment.samples, experiment.differences,
			clock_ns(), experiment.small, experiment.large,
			experiment.sequential, experiment.interleaved,
			accepted || !experiment.nearby ? "bootstrap" : "nearby",
			current->shortfall, current->disconnected, current->distance,
			candidate->shortfall, candidate->disconnected,
			candidate->distance, accepted);
	experiment.samples++;
}

void __wrap_e2fs_monitor_operation(struct e2fs_agent_policy *policy,
				    ext2_filsys fs)
{
	experiment.scoring = true;
	__real_e2fs_monitor_operation(policy, fs);
	experiment.scoring = false;
	if (policy->switches) {
		/* An accepted generated policy goes through the standard WASM path. */
		experiment.bootstrap = NULL;
		return;
	}
	if (!experiment.adapt || !experiment.bootstrap)
		return;
	if (experiment.epoch != policy->detections) {
		experiment.epoch = policy->detections;
		if (experiment.streaming)
			experiment.nearby = false;
		experiment.samples = experiment.differences = 0;
		experiment.current = (struct score){ 0 };
		experiment.candidate = (struct score){ 0 };
		if (experiment.trace)
			fprintf(stderr, "allocation_agent_json {"
				"\"kind\":\"native_detection\",\"id\":%" PRIu64 ","
				"\"ops\":%" PRIu64 ",\"time_ns\":%" PRIu64 "}\n",
				experiment.epoch, e2fs_monitor_operations(policy),
				clock_ns());
	}
	if (experiment.samples == SAMPLE_COUNT)
		review(policy);
}
