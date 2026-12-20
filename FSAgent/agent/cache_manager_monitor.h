#ifndef E2FS_CACHE_MANAGER_MONITOR_H
#define E2FS_CACHE_MANAGER_MONITOR_H

#include <stdint.h>
#include <stdbool.h>
#include "ext2fs/ext2fs.h"

struct e2fs_agent_policy;
struct e2fs_agent_observation;
struct json_object;

#define E2FS_MONITOR_REFERENCE 1000
#define E2FS_MONITOR_CURRENT 100
#define E2FS_MONITOR_SHADOW 64
#define E2FS_MONITOR_INODES 4096
#define E2FS_MONITOR_FEATURES 8

struct e2fs_agent_monitor;

int e2fs_monitor_init(struct e2fs_agent_policy *policy, const char *config,
		      const char *prompt, const char *workspace);
void e2fs_monitor_close(struct e2fs_agent_policy *policy);
/* The mount owns the monitor until all callbacks have stopped. */
void e2fs_monitor_lock_runtime(struct e2fs_agent_policy *policy);
void e2fs_monitor_unlock_runtime(struct e2fs_agent_policy *policy);
void e2fs_monitor_create(struct e2fs_agent_policy *policy, ext2_ino_t ino);
void e2fs_monitor_delete(struct e2fs_agent_policy *policy, ext2_ino_t ino);
void e2fs_monitor_write(struct e2fs_agent_policy *policy, ext2_ino_t ino,
			uint64_t start, uint64_t end, bool extend, unsigned int blocks);
void e2fs_monitor_operation(struct e2fs_agent_policy *policy, ext2_filsys fs);
uint64_t e2fs_monitor_operations(struct e2fs_agent_policy *policy);
void e2fs_monitor_observe(struct e2fs_agent_policy *policy,
			  struct e2fs_agent_observation *obs, ext2_ino_t ino);
void e2fs_monitor_shadow(struct e2fs_agent_policy *policy,
			 const struct e2fs_agent_observation *obs, int offset);
bool e2fs_monitor_try_candidate(struct e2fs_agent_policy *policy,
				struct e2fs_agent_policy *candidate,
				int *old_score, int *new_score);

#endif
