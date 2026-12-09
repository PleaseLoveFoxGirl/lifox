/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_SYSFS_H
#define FOXFS_SYSFS_H

#include <linux/types.h>
#include <linux/compiler_types.h>
#include <linux/kobject.h>

struct block_device;
struct foxfs_fs_info;
struct foxfs_device;
struct foxfs_fs_devices;
struct foxfs_block_group;
struct foxfs_space_info;
struct foxfs_qgroup;

enum foxfs_feature_set {
	FEAT_COMPAT,
	FEAT_COMPAT_RO,
	FEAT_INCOMPAT,
	FEAT_MAX
};

char *foxfs_printable_features(enum foxfs_feature_set set, u64 flags);
const char *foxfs_feature_set_name(enum foxfs_feature_set set);
int foxfs_sysfs_add_device(struct foxfs_device *device);
void foxfs_sysfs_remove_device(struct foxfs_device *device);
int foxfs_sysfs_add_fsid(struct foxfs_fs_devices *fs_devs);
void foxfs_sysfs_remove_fsid(struct foxfs_fs_devices *fs_devs);
void foxfs_sysfs_update_sprout_fsid(struct foxfs_fs_devices *fs_devices);
void foxfs_sysfs_feature_update(struct foxfs_fs_info *fs_info);
void foxfs_kobject_uevent(struct block_device *bdev, enum kobject_action action);

int __init foxfs_init_sysfs(void);
void __cold foxfs_exit_sysfs(void);
int foxfs_sysfs_add_mounted(struct foxfs_fs_info *fs_info);
void foxfs_sysfs_remove_mounted(struct foxfs_fs_info *fs_info);
void foxfs_sysfs_add_block_group_type(struct foxfs_block_group *cache);
int foxfs_sysfs_add_space_info_type(struct foxfs_space_info *space_info);
void foxfs_sysfs_remove_space_info(struct foxfs_space_info *space_info);
void foxfs_sysfs_update_devid(struct foxfs_device *device);

int foxfs_sysfs_add_one_qgroup(struct foxfs_fs_info *fs_info,
				struct foxfs_qgroup *qgroup);
void foxfs_sysfs_del_qgroups(struct foxfs_fs_info *fs_info);
int foxfs_sysfs_add_qgroups(struct foxfs_fs_info *fs_info);
void foxfs_sysfs_del_one_qgroup(struct foxfs_fs_info *fs_info,
				struct foxfs_qgroup *qgroup);
int foxfs_read_policy_to_enum(const char *str, s64 *value);

#ifdef CONFIG_FOXFS_EXPERIMENTAL
int __init foxfs_read_policy_init(void);
char *foxfs_get_mod_read_policy(void);
#endif

#endif
