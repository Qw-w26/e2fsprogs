#include "config.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_TIME_H
#include <time.h>
#endif
#include <json-c/json.h>

#include "agent_cache_manager.h"
#include "cache_manager_monitor.h"

/* See agent_doc/oracle23-calibration.md for the pilot sweep. */
#define CHANGE_THRESHOLD 0.30
#define CHANGE_PERIODS 3
#define REQUEST_MIN_OPS 1000
#define REQUEST_MIN_ALLOCATIONS 128
#define REQUEST_COOLDOWN_SECONDS 5

/* Each completed FUSE operation contributes one sample, including reads. */
struct sample {
	unsigned int writes, small, large, sequential, extend;
	unsigned int interleaved, allocations, creates, deletes, lifetimes;
	uint64_t blocks, lifetime_ops;
};

struct inode_history {
	ext2_ino_t ino;
	uint64_t created, end, writes, sequential, blocks;
};

struct generation {
	pthread_t thread;
	pthread_mutex_t lock;
	bool done;
	int status;
	uint64_t epoch;
	struct json_object *input;
	const char *config, *prompt, *workspace;
	struct e2fs_agent_policy candidate;
};

struct e2fs_agent_monitor {
	pthread_mutex_t runtime_lock;
	struct sample pending, reference[E2FS_MONITOR_REFERENCE];
	struct sample current[E2FS_MONITOR_CURRENT];
	struct inode_history inode[E2FS_MONITOR_INODES];
	struct e2fs_agent_observation shadow[E2FS_MONITOR_SHADOW];
	int shadow_offsets[E2FS_MONITOR_SHADOW];
	unsigned int reference_count, reference_pos, current_count, shadow_count;
	unsigned int shadow_pos, consecutive;
	uint64_t operations, last_attempt_ops, last_attempt_allocations;
	uint64_t last_attempt_time;
	ext2_ino_t last_writer;
	double score;
	double features[E2FS_MONITOR_FEATURES];
	char *config, *prompt, *workspace;
	struct generation *job;
	bool trace;
};

static uint64_t now_seconds(void)
{
	struct timespec ts;

	return clock_gettime(CLOCK_MONOTONIC, &ts) ? 0 : ts.tv_sec;
}

static struct inode_history *history(struct e2fs_agent_monitor *m,
				     ext2_ino_t ino)
{
	struct inode_history *h = &m->inode[ino % E2FS_MONITOR_INODES];

	if (h->ino != ino) {
		memset(h, 0, sizeof(*h));
		h->ino = ino;
	}
	return h;
}

int e2fs_monitor_init(struct e2fs_agent_policy *policy, const char *config,
		      const char *prompt, const char *workspace)
{
	struct e2fs_agent_monitor *m = calloc(1, sizeof(*m));

	if (!m)
		return -1;
	if (pthread_mutex_init(&m->runtime_lock, NULL)) {
		free(m);
		return -1;
	}
	policy->monitor = m;
	m->config = realpath(config, NULL);
	m->prompt = realpath(prompt, NULL);
	m->workspace = realpath(workspace, NULL);
	if (!m->config || !m->prompt || !m->workspace) {
		e2fs_monitor_close(policy);
		return -1;
	}
	m->last_attempt_time = now_seconds();
	m->trace = getenv("E2FS_AGENT_CALIBRATION_TRACE") != NULL;
	return 0;
}

void e2fs_monitor_lock_runtime(struct e2fs_agent_policy *policy)
{
	if (policy->monitor)
		pthread_mutex_lock(&policy->monitor->runtime_lock);
}

void e2fs_monitor_unlock_runtime(struct e2fs_agent_policy *policy)
{
	if (policy->monitor)
		pthread_mutex_unlock(&policy->monitor->runtime_lock);
}

void e2fs_monitor_create(struct e2fs_agent_policy *policy, ext2_ino_t ino)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	struct inode_history *h;

	if (!m)
		return;
	h = history(m, ino);
	memset(h, 0, sizeof(*h));
	h->ino = ino;
	h->created = m->operations + 1;
	m->pending.creates++;
}

void e2fs_monitor_delete(struct e2fs_agent_policy *policy, ext2_ino_t ino)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	struct inode_history *h;

	if (!m)
		return;
	h = history(m, ino);
	m->pending.deletes++;
	if (h->created) {
		m->pending.lifetimes++;
		m->pending.lifetime_ops += m->operations + 1 - h->created;
	}
	memset(h, 0, sizeof(*h));
}

void e2fs_monitor_write(struct e2fs_agent_policy *policy, ext2_ino_t ino,
			uint64_t start, uint64_t end, bool extend, unsigned int blocks)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	struct inode_history *h;
	bool sequential;

	if (!m || end <= start)
		return;
	h = history(m, ino);
	sequential = h->writes && h->end == start;
	m->pending.writes++;
	m->pending.blocks += blocks;
	m->pending.small += blocks <= 2;
	m->pending.large += blocks >= 8;
	m->pending.sequential += sequential;
	m->pending.extend += extend;
	if (blocks) {
		m->pending.allocations++;
		m->pending.interleaved += m->last_writer && m->last_writer != ino;
		m->last_writer = ino;
	}
	h->writes++;
	h->blocks += blocks;
	h->sequential += sequential;
	h->end = end;
}

static double ratio(uint64_t numerator, uint64_t denominator)
{
	return denominator ? (double)numerator / denominator : 0;
}

static void summarize(const struct sample *window, unsigned int count,
		      double *f)
{
	struct sample sum = { 0 };
	unsigned int i;

	for (i = 0; i < count; i++) {
		const struct sample *s = &window[i];

		sum.writes += s->writes;
		sum.blocks += s->blocks;
		sum.small += s->small;
		sum.large += s->large;
		sum.sequential += s->sequential;
		sum.extend += s->extend;
		sum.interleaved += s->interleaved;
		sum.allocations += s->allocations;
		sum.creates += s->creates;
		sum.deletes += s->deletes;
		sum.lifetimes += s->lifetimes;
		sum.lifetime_ops += s->lifetime_ops;
	}
	f[0] = ratio(sum.blocks, sum.writes);
	f[1] = ratio(sum.lifetime_ops, sum.lifetimes);
	f[2] = ratio(sum.sequential, sum.writes);
	f[3] = ratio(sum.extend, sum.writes);
	f[4] = ratio(sum.interleaved, sum.allocations);
	f[5] = ratio(sum.deletes, sum.creates + sum.deletes);
	f[6] = ratio(sum.small, sum.writes);
	f[7] = ratio(sum.large, sum.writes);
}

static unsigned int percent(double value)
{
	return (unsigned int)(100 * value + 0.5);
}

void e2fs_monitor_observe(struct e2fs_agent_policy *policy,
			  struct e2fs_agent_observation *obs, ext2_ino_t ino)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	struct inode_history *h;

	if (!m)
		return;
	h = history(m, ino);
	obs->file_sequential = percent(ratio(h->sequential, h->writes));
	obs->file_average = h->writes ? h->blocks / h->writes : 0;
	obs->small = percent(m->features[6]);
	obs->large = percent(m->features[7]);
	obs->sequential = percent(m->features[2]);
	obs->interleaved = percent(m->features[4]);
	obs->change = percent(m->score);
}

void e2fs_monitor_shadow(struct e2fs_agent_policy *policy,
			 const struct e2fs_agent_observation *obs, int offset)
{
	struct e2fs_agent_monitor *m = policy->monitor;

	if (!m)
		return;
	m->shadow[m->shadow_pos] = *obs;
	m->shadow_offsets[m->shadow_pos] = offset;
	m->shadow_pos = (m->shadow_pos + 1) % E2FS_MONITOR_SHADOW;
	if (m->shadow_count < E2FS_MONITOR_SHADOW)
		m->shadow_count++;
}

static void *generate(void *arg)
{
	struct generation *job = arg;

	job->status = e2fs_agent_generate(job->input, job->config, job->prompt,
					  job->workspace, &job->candidate);
	fprintf(stderr, "allocation_agent_generation status=%d\n", job->status);
	pthread_mutex_lock(&job->lock);
	job->done = true;
	pthread_mutex_unlock(&job->lock);
	return NULL;
}

static void free_job(struct generation *job)
{
	pthread_join(job->thread, NULL);
	e2fs_agent_close(&job->candidate);
	json_object_put(job->input);
	pthread_mutex_destroy(&job->lock);
	free(job);
}

void e2fs_monitor_close(struct e2fs_agent_policy *policy)
{
	struct e2fs_agent_monitor *m = policy->monitor;

	if (!m)
		return;
	if (m->job)
		free_job(m->job);
	free(m->config);
	free(m->prompt);
	free(m->workspace);
	pthread_mutex_destroy(&m->runtime_lock);
	free(m);
	policy->monitor = NULL;
}

static int utility(const struct e2fs_agent_observation *obs, int offset)
{
	uint64_t bit, mask;
	unsigned int run = 0, need = obs->remaining;

	if (offset < 0 || offset >= 64)
		return -1;
	bit = UINT64_C(1) << offset;
	if (!(obs->free_mask & bit))
		return -1;
	mask = obs->free_mask >> offset;
	while ((mask & 1) && run < need) {
		run++;
		mask >>= 1;
	}
	return 2 * run + ((obs->adjacent & bit) ? 2 : 0);
}

bool e2fs_monitor_try_candidate(struct e2fs_agent_policy *policy,
				struct e2fs_agent_policy *candidate,
				int *old_score, int *new_score)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	struct e2fs_agent_runtime *old;
	unsigned int i, prediction;
	int score, offset;
	bool accepted = false;

	*old_score = *new_score = 0;
	if (!m || !candidate->active)
		return false;
	e2fs_monitor_lock_runtime(policy);
	if (m->shadow_count < 16)
		goto out;
	for (i = 0; i < m->shadow_count; i++) {
		const struct e2fs_agent_observation *obs = &m->shadow[i];

		offset = e2fs_agent_choose(candidate->runtime, obs, &prediction);
		score = utility(obs, offset);
		if (score < 0)
			goto out;
		*new_score += score;
		score = utility(obs, m->shadow_offsets[i]);
		if (score < 0)
			goto out;
		*old_score += score;
	}
	if (*new_score <= *old_score ||
	    (candidate->source && e2fs_agent_publish(m->workspace, candidate->source)))
		goto out;
	old = policy->runtime;
	policy->runtime = candidate->runtime;
	policy->active = true;
	candidate->runtime = old;
	policy->switches++;
	m->shadow_count = 0;
	m->shadow_pos = 0;
	accepted = true;
out:
	e2fs_monitor_unlock_runtime(policy);
	return accepted;
}

static void poll_generation(struct e2fs_agent_policy *policy)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	struct generation *job = m->job;
	struct timespec started, finished;
	unsigned int samples = m->shadow_count;
	int old_score = 0, new_score = 0;
	bool done, pass = false;

	if (!job)
		return;
	pthread_mutex_lock(&job->lock);
	done = job->done;
	pthread_mutex_unlock(&job->lock);
	if (!done || (job->status > 0 && samples < 16))
		return;
	clock_gettime(CLOCK_MONOTONIC, &started);
	if (job->status > 0 && job->epoch == policy->detections)
		pass = e2fs_monitor_try_candidate(policy, &job->candidate,
						  &old_score, &new_score);
	clock_gettime(CLOCK_MONOTONIC, &finished);
	fprintf(stderr, "allocation_agent_shadow ops=%llu samples=%u old=%d new=%d accepted=%d ns=%lld\n",
		(unsigned long long)m->operations, samples,
		old_score, new_score, pass,
		(long long)(finished.tv_sec - started.tv_sec) * 1000000000 +
		finished.tv_nsec - started.tv_nsec);
	free_job(job);
	m->job = NULL;
}

static void request_generation(struct e2fs_agent_policy *policy, ext2_filsys fs)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	struct generation *job = calloc(1, sizeof(*job));
	static const char *names[] = { "write_size", "file_lifetime", "sequential_writes",
		"file_extension", "inode_interleaving", "deletion_share",
		"small_writes", "large_writes" };
	unsigned int i;

	if (!job)
		return;
	job->input = e2fs_agent_input(fs);
	if (!job->input) {
		free(job);
		return;
	}
	for (i = 0; i < E2FS_MONITOR_FEATURES; i++) {
		double value = m->features[i];
		const char *label = value < 0.25 ? "low" : value > 0.75 ? "high" : "mixed";

		if (i == 0)
			label = value <= 2 ? "small writes" : value >= 8 ? "large writes" : "medium writes";
		if (i == 1)
			label = value == 0 ? "unknown" : value < 100 ? "short lived" : "long lived";
		json_object_object_add(job->input, names[i], json_object_new_string(label));
	}
	job->config = m->config;
	job->prompt = m->prompt;
	job->workspace = m->workspace;
	job->candidate.debug = policy->debug;
	job->epoch = policy->detections;
	pthread_mutex_init(&job->lock, NULL);
	if (pthread_create(&job->thread, NULL, generate, job)) {
		pthread_mutex_destroy(&job->lock);
		json_object_put(job->input);
		free(job);
		return;
	}
	m->job = job;
	/* Evaluate the candidate against allocations observed during generation. */
	m->shadow_count = 0;
	m->shadow_pos = 0;
	policy->invocations++;
	m->last_attempt_ops = m->operations;
	m->last_attempt_allocations = policy->decisions;
	m->last_attempt_time = now_seconds();
}

void e2fs_monitor_operation(struct e2fs_agent_policy *policy, ext2_filsys fs)
{
	struct e2fs_agent_monitor *m = policy->monitor;
	double reference[E2FS_MONITOR_FEATURES], delta, total = 0;
	unsigned int i, changed = 0;

	if (!m)
		return;
	m->operations++;
	if (m->trace) {
		const struct sample *s = &m->pending;

		fprintf(stderr, "allocation_agent_sample %llu,%llu,%llu,%u,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%llu\n",
			(unsigned long long)m->operations,
			(unsigned long long)(now_seconds() - m->last_attempt_time),
			(unsigned long long)policy->decisions,
			s->writes, (unsigned long long)s->blocks, s->small,
			s->large, s->sequential, s->extend, s->interleaved,
			s->allocations, s->creates, s->deletes, s->lifetimes,
			(unsigned long long)s->lifetime_ops);
	}
	poll_generation(policy);
	if (m->reference_count < E2FS_MONITOR_REFERENCE) {
		m->reference[m->reference_count++] = m->pending;
		if (!(m->reference_count % E2FS_MONITOR_CURRENT))
			summarize(m->reference, m->reference_count, m->features);
		memset(&m->pending, 0, sizeof(m->pending));
		return;
	}
	m->current[m->current_count++] = m->pending;
	memset(&m->pending, 0, sizeof(m->pending));
	if (m->current_count < E2FS_MONITOR_CURRENT)
		return;
	summarize(m->reference, m->reference_count, reference);
	summarize(m->current, m->current_count, m->features);
	for (i = 0; i < E2FS_MONITOR_FEATURES; i++) {
		delta = m->features[i] - reference[i];
		if (delta < 0)
			delta = -delta;
		if (i < 2) {
			double scale = reference[i] > 1 ? reference[i] : 1;

			delta /= scale;
		}
		if (delta > 1)
			delta = 1;
		total += delta;
		changed += delta >= 0.25;
	}
	m->score = total / E2FS_MONITOR_FEATURES;
	if (m->score >= CHANGE_THRESHOLD && changed >= 2)
		m->consecutive++;
	else
		m->consecutive = 0;
	if (policy->debug)
		fprintf(stderr, "allocation_agent_monitor ops=%llu score=%.3f changed=%u consecutive=%u\n",
			(unsigned long long)m->operations, m->score, changed, m->consecutive);
	if (m->consecutive >= CHANGE_PERIODS) {
		policy->detections++;
		fprintf(stderr, "allocation_agent_detection ops=%llu score=%.3f\n",
			(unsigned long long)m->operations, m->score);
		if (!m->trace && !m->job &&
		    m->operations - m->last_attempt_ops >= REQUEST_MIN_OPS &&
		    policy->decisions - m->last_attempt_allocations >=
			    REQUEST_MIN_ALLOCATIONS &&
		    now_seconds() - m->last_attempt_time >= REQUEST_COOLDOWN_SECONDS)
			request_generation(policy, fs);
		/* Relearn the stable phase after a significant change. */
		m->reference_count = E2FS_MONITOR_CURRENT;
		memcpy(m->reference, m->current, sizeof(m->current));
		m->reference_pos = 0;
		m->consecutive = 0;
	} else if (!m->consecutive) {
		for (i = 0; i < m->current_count; i++) {
			m->reference[m->reference_pos] = m->current[i];
			m->reference_pos = (m->reference_pos + 1) % E2FS_MONITOR_REFERENCE;
		}
	}
	m->current_count = 0;
}

uint64_t e2fs_monitor_operations(struct e2fs_agent_policy *policy)
{
	return policy->monitor ? policy->monitor->operations : 0;
}
