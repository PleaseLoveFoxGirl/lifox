// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/completion.h>
#include <linux/bug.h>
#include <linux/list.h>
#include <linux/string_choices.h>
#include "messages.h"
#include "ctree.h"
#include "discard.h"
#include "disk-io.h"
#include "send.h"
#include "transaction.h"
#include "sysfs.h"
#include "volumes.h"
#include "space-info.h"
#include "block-group.h"
#include "qgroup.h"
#include "misc.h"
#include "fs.h"
#include "accessors.h"

/*
 * Structure name                       Path
 * --------------------------------------------------------------------------
 * foxfs_supported_static_feature_attrs /sys/fs/foxfs/features
 * foxfs_supported_feature_attrs	/sys/fs/foxfs/features and
 *					/sys/fs/foxfs/<uuid>/features
 * foxfs_attrs				/sys/fs/foxfs/<uuid>
 * devid_attrs				/sys/fs/foxfs/<uuid>/devinfo/<devid>
 * allocation_attrs			/sys/fs/foxfs/<uuid>/allocation
 * qgroup_attrs				/sys/fs/foxfs/<uuid>/qgroups/<level>_<qgroupid>
 * space_info_attrs			/sys/fs/foxfs/<uuid>/allocation/<bg-type>
 * raid_attrs				/sys/fs/foxfs/<uuid>/allocation/<bg-type>/<bg-profile>
 * discard_attrs			/sys/fs/foxfs/<uuid>/discard
 *
 * When built with FOXFS_CONFIG_DEBUG:
 *
 * foxfs_debug_feature_attrs		/sys/fs/foxfs/debug
 * foxfs_debug_mount_attrs		/sys/fs/foxfs/<uuid>/debug
 */

struct foxfs_feature_attr {
	struct kobj_attribute kobj_attr;
	enum foxfs_feature_set feature_set;
	u64 feature_bit;
};

/* For raid type sysfs entries */
struct raid_kobject {
	u64 flags;
	struct kobject kobj;
};

#define __INIT_KOBJ_ATTR(_name, _mode, _show, _store)			\
{									\
	.attr	= { .name = __stringify(_name), .mode = _mode },	\
	.show	= _show,						\
	.store	= _store,						\
}

#define FOXFS_ATTR_W(_prefix, _name, _store)			        \
	static struct kobj_attribute foxfs_attr_##_prefix##_##_name =	\
			__INIT_KOBJ_ATTR(_name, 0200, NULL, _store)

#define FOXFS_ATTR_RW(_prefix, _name, _show, _store)			\
	static struct kobj_attribute foxfs_attr_##_prefix##_##_name =	\
			__INIT_KOBJ_ATTR(_name, 0644, _show, _store)

#define FOXFS_ATTR(_prefix, _name, _show)				\
	static struct kobj_attribute foxfs_attr_##_prefix##_##_name =	\
			__INIT_KOBJ_ATTR(_name, 0444, _show, NULL)

#define FOXFS_ATTR_PTR(_prefix, _name)					\
	(&foxfs_attr_##_prefix##_##_name.attr)

#define FOXFS_FEAT_ATTR(_name, _feature_set, _feature_prefix, _feature_bit)  \
static struct foxfs_feature_attr foxfs_attr_features_##_name = {	     \
	.kobj_attr = __INIT_KOBJ_ATTR(_name, S_IRUGO,			     \
				      foxfs_feature_attr_show, NULL),	     \
	.feature_set	= _feature_set,					     \
	.feature_bit	= _feature_prefix ##_## _feature_bit,		     \
}
#define FOXFS_FEAT_ATTR_PTR(_name)					     \
	(&foxfs_attr_features_##_name.kobj_attr.attr)

#define FOXFS_FEAT_ATTR_COMPAT(name, feature) \
	FOXFS_FEAT_ATTR(name, FEAT_COMPAT, FOXFS_FEATURE_COMPAT, feature)
#define FOXFS_FEAT_ATTR_COMPAT_RO(name, feature) \
	FOXFS_FEAT_ATTR(name, FEAT_COMPAT_RO, FOXFS_FEATURE_COMPAT_RO, feature)
#define FOXFS_FEAT_ATTR_INCOMPAT(name, feature) \
	FOXFS_FEAT_ATTR(name, FEAT_INCOMPAT, FOXFS_FEATURE_INCOMPAT, feature)

static inline struct foxfs_fs_info *to_fs_info(struct kobject *kobj);
static inline struct foxfs_fs_devices *to_fs_devs(struct kobject *kobj);
static struct kobject *get_foxfs_kobj(struct kobject *kobj);

static struct foxfs_feature_attr *to_foxfs_feature_attr(struct kobj_attribute *a)
{
	return container_of(a, struct foxfs_feature_attr, kobj_attr);
}

static struct kobj_attribute *attr_to_foxfs_attr(struct attribute *attr)
{
	return container_of(attr, struct kobj_attribute, attr);
}

static struct foxfs_feature_attr *attr_to_foxfs_feature_attr(
		struct attribute *attr)
{
	return to_foxfs_feature_attr(attr_to_foxfs_attr(attr));
}

static u64 get_features(struct foxfs_fs_info *fs_info,
			enum foxfs_feature_set set)
{
	struct foxfs_super_block *disk_super = fs_info->super_copy;
	if (set == FEAT_COMPAT)
		return foxfs_super_compat_flags(disk_super);
	else if (set == FEAT_COMPAT_RO)
		return foxfs_super_compat_ro_flags(disk_super);
	else
		return foxfs_super_incompat_flags(disk_super);
}

static ssize_t foxfs_feature_attr_show(struct kobject *kobj,
				       struct kobj_attribute *a, char *buf)
{
	int val = 0;
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	struct foxfs_feature_attr *fa = to_foxfs_feature_attr(a);

	if (fs_info) {
		u64 features = get_features(fs_info, fa->feature_set);
		if (features & fa->feature_bit)
			val = 1;
	}

	return sysfs_emit(buf, "%d\n", val);
}

static umode_t foxfs_feature_visible(struct kobject *kobj,
				     struct attribute *attr, int unused)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	umode_t mode = attr->mode;

	if (fs_info) {
		struct foxfs_feature_attr *fa;
		u64 features;

		fa = attr_to_foxfs_feature_attr(attr);
		features = get_features(fs_info, fa->feature_set);

		if (!(features & fa->feature_bit))
			mode = 0;
	}

	return mode;
}

FOXFS_FEAT_ATTR_INCOMPAT(default_subvol, DEFAULT_SUBVOL);
FOXFS_FEAT_ATTR_INCOMPAT(mixed_groups, MIXED_GROUPS);
FOXFS_FEAT_ATTR_INCOMPAT(compress_lzo, COMPRESS_LZO);
FOXFS_FEAT_ATTR_INCOMPAT(compress_zstd, COMPRESS_ZSTD);
FOXFS_FEAT_ATTR_INCOMPAT(extended_iref, EXTENDED_IREF);
FOXFS_FEAT_ATTR_INCOMPAT(raid56, RAID56);
FOXFS_FEAT_ATTR_INCOMPAT(skinny_metadata, SKINNY_METADATA);
FOXFS_FEAT_ATTR_INCOMPAT(no_holes, NO_HOLES);
FOXFS_FEAT_ATTR_INCOMPAT(metadata_uuid, METADATA_UUID);
FOXFS_FEAT_ATTR_COMPAT_RO(free_space_tree, FREE_SPACE_TREE);
FOXFS_FEAT_ATTR_COMPAT_RO(block_group_tree, BLOCK_GROUP_TREE);
FOXFS_FEAT_ATTR_INCOMPAT(raid1c34, RAID1C34);
FOXFS_FEAT_ATTR_INCOMPAT(simple_quota, SIMPLE_QUOTA);
#ifdef CONFIG_BLK_DEV_ZONED
FOXFS_FEAT_ATTR_INCOMPAT(zoned, ZONED);
#endif
#ifdef CONFIG_FOXFS_EXPERIMENTAL
/* Remove once support for extent tree v2 is feature complete */
FOXFS_FEAT_ATTR_INCOMPAT(extent_tree_v2, EXTENT_TREE_V2);
/* Remove once support for raid stripe tree is feature complete. */
FOXFS_FEAT_ATTR_INCOMPAT(raid_stripe_tree, RAID_STRIPE_TREE);
/* Remove once support for remap tree is feature complete. */
FOXFS_FEAT_ATTR_INCOMPAT(remap_tree, REMAP_TREE);
#endif
#ifdef CONFIG_FS_VERITY
FOXFS_FEAT_ATTR_COMPAT_RO(verity, VERITY);
#endif

/*
 * Features which depend on feature bits and may differ between each fs.
 *
 * /sys/fs/foxfs/features      - all available features implemented by this version
 * /sys/fs/foxfs/UUID/features - features of the fs which are enabled or
 *                               can be changed on a mounted filesystem.
 */
static struct attribute *foxfs_supported_feature_attrs[] = {
	FOXFS_FEAT_ATTR_PTR(default_subvol),
	FOXFS_FEAT_ATTR_PTR(mixed_groups),
	FOXFS_FEAT_ATTR_PTR(compress_lzo),
	FOXFS_FEAT_ATTR_PTR(compress_zstd),
	FOXFS_FEAT_ATTR_PTR(extended_iref),
	FOXFS_FEAT_ATTR_PTR(raid56),
	FOXFS_FEAT_ATTR_PTR(skinny_metadata),
	FOXFS_FEAT_ATTR_PTR(no_holes),
	FOXFS_FEAT_ATTR_PTR(metadata_uuid),
	FOXFS_FEAT_ATTR_PTR(free_space_tree),
	FOXFS_FEAT_ATTR_PTR(raid1c34),
	FOXFS_FEAT_ATTR_PTR(block_group_tree),
	FOXFS_FEAT_ATTR_PTR(simple_quota),
#ifdef CONFIG_BLK_DEV_ZONED
	FOXFS_FEAT_ATTR_PTR(zoned),
#endif
#ifdef CONFIG_FOXFS_EXPERIMENTAL
	FOXFS_FEAT_ATTR_PTR(extent_tree_v2),
	FOXFS_FEAT_ATTR_PTR(raid_stripe_tree),
	FOXFS_FEAT_ATTR_PTR(remap_tree),
#endif
#ifdef CONFIG_FS_VERITY
	FOXFS_FEAT_ATTR_PTR(verity),
#endif
	NULL
};

static const struct attribute_group foxfs_feature_attr_group = {
	.name = "features",
	.is_visible = foxfs_feature_visible,
	.attrs = foxfs_supported_feature_attrs,
};

static ssize_t rmdir_subvol_show(struct kobject *kobj,
				 struct kobj_attribute *ka, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
FOXFS_ATTR(static_feature, rmdir_subvol, rmdir_subvol_show);

static ssize_t supported_checksums_show(struct kobject *kobj,
					struct kobj_attribute *a, char *buf)
{
	ssize_t ret = 0;
	int i;

	for (i = 0; i < foxfs_get_num_csums(); i++) {
		/*
		 * This "trick" only works as long as 'enum foxfs_csum_type' has
		 * no holes in it
		 */
		ret += sysfs_emit_at(buf, ret, "%s%s", (i == 0 ? "" : " "),
				     foxfs_super_csum_name(i));

	}

	ret += sysfs_emit_at(buf, ret, "\n");
	return ret;
}
FOXFS_ATTR(static_feature, supported_checksums, supported_checksums_show);

static ssize_t send_stream_version_show(struct kobject *kobj,
					struct kobj_attribute *ka, char *buf)
{
	return sysfs_emit(buf, "%d\n", FOXFS_SEND_STREAM_VERSION);
}
FOXFS_ATTR(static_feature, send_stream_version, send_stream_version_show);

static const char *rescue_opts[] = {
	"usebackuproot",
	"nologreplay",
	"ignorebadroots",
	"ignoredatacsums",
	"ignoremetacsums",
	"ignoresuperflags",
	"all",
};

static ssize_t supported_rescue_options_show(struct kobject *kobj,
					     struct kobj_attribute *a,
					     char *buf)
{
	ssize_t ret = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(rescue_opts); i++)
		ret += sysfs_emit_at(buf, ret, "%s%s", (i ? " " : ""), rescue_opts[i]);
	ret += sysfs_emit_at(buf, ret, "\n");
	return ret;
}
FOXFS_ATTR(static_feature, supported_rescue_options,
	   supported_rescue_options_show);

static ssize_t supported_sectorsizes_show(struct kobject *kobj,
					  struct kobj_attribute *a,
					  char *buf)
{
	ssize_t ret = 0;
	bool has_output = false;

	for (u32 cur = FOXFS_MIN_BLOCKSIZE; cur <= FOXFS_MAX_BLOCKSIZE; cur *= 2) {
		if (!foxfs_supported_blocksize(cur))
			continue;
		if (has_output)
			ret += sysfs_emit_at(buf, ret, " ");
		ret += sysfs_emit_at(buf, ret, "%u", cur);
		has_output = true;
	}
	ret += sysfs_emit_at(buf, ret, "\n");
	return ret;
}
FOXFS_ATTR(static_feature, supported_sectorsizes,
	   supported_sectorsizes_show);

static ssize_t acl_show(struct kobject *kobj, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", IS_ENABLED(CONFIG_FOXFS_FS_POSIX_ACL));
}
FOXFS_ATTR(static_feature, acl, acl_show);

static ssize_t temp_fsid_supported_show(struct kobject *kobj,
					struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
FOXFS_ATTR(static_feature, temp_fsid, temp_fsid_supported_show);

/*
 * Features which only depend on kernel version.
 *
 * These are listed in /sys/fs/foxfs/features along with
 * foxfs_supported_feature_attrs.
 */
static struct attribute *foxfs_supported_static_feature_attrs[] = {
	FOXFS_ATTR_PTR(static_feature, acl),
	FOXFS_ATTR_PTR(static_feature, rmdir_subvol),
	FOXFS_ATTR_PTR(static_feature, supported_checksums),
	FOXFS_ATTR_PTR(static_feature, send_stream_version),
	FOXFS_ATTR_PTR(static_feature, supported_rescue_options),
	FOXFS_ATTR_PTR(static_feature, supported_sectorsizes),
	FOXFS_ATTR_PTR(static_feature, temp_fsid),
	NULL
};

static const struct attribute_group foxfs_static_feature_attr_group = {
	.name = "features",
	.attrs = foxfs_supported_static_feature_attrs,
};

/*
 * Discard statistics and tunables
 */
#define discard_to_fs_info(_kobj)	to_fs_info(get_foxfs_kobj(_kobj))

static ssize_t foxfs_discardable_bytes_show(struct kobject *kobj,
					    struct kobj_attribute *a,
					    char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%lld\n",
			atomic64_read(&fs_info->discard_ctl.discardable_bytes));
}
FOXFS_ATTR(discard, discardable_bytes, foxfs_discardable_bytes_show);

static ssize_t foxfs_discardable_extents_show(struct kobject *kobj,
					      struct kobj_attribute *a,
					      char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%d\n",
			atomic_read(&fs_info->discard_ctl.discardable_extents));
}
FOXFS_ATTR(discard, discardable_extents, foxfs_discardable_extents_show);

static ssize_t foxfs_discard_bitmap_bytes_show(struct kobject *kobj,
					       struct kobj_attribute *a,
					       char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%llu\n",
			  fs_info->discard_ctl.discard_bitmap_bytes);
}
FOXFS_ATTR(discard, discard_bitmap_bytes, foxfs_discard_bitmap_bytes_show);

static ssize_t foxfs_discard_bytes_saved_show(struct kobject *kobj,
					      struct kobj_attribute *a,
					      char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%lld\n",
		atomic64_read(&fs_info->discard_ctl.discard_bytes_saved));
}
FOXFS_ATTR(discard, discard_bytes_saved, foxfs_discard_bytes_saved_show);

static ssize_t foxfs_discard_extent_bytes_show(struct kobject *kobj,
					       struct kobj_attribute *a,
					       char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%llu\n",
			  fs_info->discard_ctl.discard_extent_bytes);
}
FOXFS_ATTR(discard, discard_extent_bytes, foxfs_discard_extent_bytes_show);

static ssize_t foxfs_discard_iops_limit_show(struct kobject *kobj,
					     struct kobj_attribute *a,
					     char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%u\n",
			  READ_ONCE(fs_info->discard_ctl.iops_limit));
}

static ssize_t foxfs_discard_iops_limit_store(struct kobject *kobj,
					      struct kobj_attribute *a,
					      const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);
	struct foxfs_discard_ctl *discard_ctl = &fs_info->discard_ctl;
	u32 iops_limit;
	int ret;

	ret = kstrtou32(buf, 10, &iops_limit);
	if (ret)
		return -EINVAL;

	WRITE_ONCE(discard_ctl->iops_limit, iops_limit);
	foxfs_discard_calc_delay(discard_ctl);
	foxfs_discard_schedule_work(discard_ctl, true);
	return len;
}
FOXFS_ATTR_RW(discard, iops_limit, foxfs_discard_iops_limit_show,
	      foxfs_discard_iops_limit_store);

static ssize_t foxfs_discard_kbps_limit_show(struct kobject *kobj,
					     struct kobj_attribute *a,
					     char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%u\n",
			  READ_ONCE(fs_info->discard_ctl.kbps_limit));
}

static ssize_t foxfs_discard_kbps_limit_store(struct kobject *kobj,
					      struct kobj_attribute *a,
					      const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);
	struct foxfs_discard_ctl *discard_ctl = &fs_info->discard_ctl;
	u32 kbps_limit;
	int ret;

	ret = kstrtou32(buf, 10, &kbps_limit);
	if (ret)
		return -EINVAL;

	WRITE_ONCE(discard_ctl->kbps_limit, kbps_limit);
	foxfs_discard_schedule_work(discard_ctl, true);
	return len;
}
FOXFS_ATTR_RW(discard, kbps_limit, foxfs_discard_kbps_limit_show,
	      foxfs_discard_kbps_limit_store);

static ssize_t foxfs_discard_max_discard_size_show(struct kobject *kobj,
						   struct kobj_attribute *a,
						   char *buf)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);

	return sysfs_emit(buf, "%llu\n",
			  READ_ONCE(fs_info->discard_ctl.max_discard_size));
}

static ssize_t foxfs_discard_max_discard_size_store(struct kobject *kobj,
						    struct kobj_attribute *a,
						    const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = discard_to_fs_info(kobj);
	struct foxfs_discard_ctl *discard_ctl = &fs_info->discard_ctl;
	u64 max_discard_size;
	int ret;

	ret = kstrtou64(buf, 10, &max_discard_size);
	if (ret)
		return -EINVAL;

	WRITE_ONCE(discard_ctl->max_discard_size, max_discard_size);

	return len;
}
FOXFS_ATTR_RW(discard, max_discard_size, foxfs_discard_max_discard_size_show,
	      foxfs_discard_max_discard_size_store);

/*
 * Per-filesystem stats for discard (when mounted with discard=async).
 *
 * Path: /sys/fs/foxfs/<uuid>/discard/
 */
static const struct attribute *discard_attrs[] = {
	FOXFS_ATTR_PTR(discard, discardable_bytes),
	FOXFS_ATTR_PTR(discard, discardable_extents),
	FOXFS_ATTR_PTR(discard, discard_bitmap_bytes),
	FOXFS_ATTR_PTR(discard, discard_bytes_saved),
	FOXFS_ATTR_PTR(discard, discard_extent_bytes),
	FOXFS_ATTR_PTR(discard, iops_limit),
	FOXFS_ATTR_PTR(discard, kbps_limit),
	FOXFS_ATTR_PTR(discard, max_discard_size),
	NULL,
};

#ifdef CONFIG_FOXFS_DEBUG

/*
 * Per-filesystem runtime debugging exported via sysfs.
 *
 * Path: /sys/fs/foxfs/UUID/debug/
 */
static const struct attribute *foxfs_debug_mount_attrs[] = {
	NULL,
};

/*
 * Runtime debugging exported via sysfs, applies to all mounted filesystems.
 *
 * Path: /sys/fs/foxfs/debug
 */
static struct attribute *foxfs_debug_feature_attrs[] = {
	NULL
};

static const struct attribute_group foxfs_debug_feature_attr_group = {
	.name = "debug",
	.attrs = foxfs_debug_feature_attrs,
};

#endif

static ssize_t foxfs_show_u64(u64 *value_ptr, spinlock_t *lock, char *buf)
{
	u64 val;
	if (lock)
		spin_lock(lock);
	val = *value_ptr;
	if (lock)
		spin_unlock(lock);
	return sysfs_emit(buf, "%llu\n", val);
}

static ssize_t global_rsv_size_show(struct kobject *kobj,
				    struct kobj_attribute *ka, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj->parent);
	struct foxfs_block_rsv *block_rsv = &fs_info->global_block_rsv;
	return foxfs_show_u64(&block_rsv->size, &block_rsv->lock, buf);
}
FOXFS_ATTR(allocation, global_rsv_size, global_rsv_size_show);

static ssize_t global_rsv_reserved_show(struct kobject *kobj,
					struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj->parent);
	struct foxfs_block_rsv *block_rsv = &fs_info->global_block_rsv;
	return foxfs_show_u64(&block_rsv->reserved, &block_rsv->lock, buf);
}
FOXFS_ATTR(allocation, global_rsv_reserved, global_rsv_reserved_show);

#define to_space_info(_kobj) container_of(_kobj, struct foxfs_space_info, kobj)
#define to_raid_kobj(_kobj) container_of(_kobj, struct raid_kobject, kobj)

static ssize_t raid_bytes_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf);
FOXFS_ATTR(raid, total_bytes, raid_bytes_show);
FOXFS_ATTR(raid, used_bytes, raid_bytes_show);

static ssize_t raid_bytes_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)

{
	struct foxfs_space_info *sinfo = to_space_info(kobj->parent);
	struct foxfs_block_group *block_group;
	int index = foxfs_bg_flags_to_raid_index(to_raid_kobj(kobj)->flags);
	u64 val = 0;

	down_read(&sinfo->groups_sem);
	list_for_each_entry(block_group, &sinfo->block_groups[index], list) {
		if (&attr->attr == FOXFS_ATTR_PTR(raid, total_bytes))
			val += block_group->length;
		else
			val += block_group->used;
	}
	up_read(&sinfo->groups_sem);
	return sysfs_emit(buf, "%llu\n", val);
}

/*
 * Allocation information about block group profiles.
 *
 * Path: /sys/fs/foxfs/<uuid>/allocation/<bg-type>/<bg-profile>/
 */
static struct attribute *raid_attrs[] = {
	FOXFS_ATTR_PTR(raid, total_bytes),
	FOXFS_ATTR_PTR(raid, used_bytes),
	NULL
};
ATTRIBUTE_GROUPS(raid);

static void release_raid_kobj(struct kobject *kobj)
{
	kfree(to_raid_kobj(kobj));
}

static const struct kobj_type foxfs_raid_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.release = release_raid_kobj,
	.default_groups = raid_groups,
};

#define SPACE_INFO_ATTR(field)						\
static ssize_t foxfs_space_info_show_##field(struct kobject *kobj,	\
					     struct kobj_attribute *a,	\
					     char *buf)			\
{									\
	struct foxfs_space_info *sinfo = to_space_info(kobj);		\
	return foxfs_show_u64(&sinfo->field, &sinfo->lock, buf);	\
}									\
FOXFS_ATTR(space_info, field, foxfs_space_info_show_##field)

static ssize_t foxfs_chunk_size_show(struct kobject *kobj,
				     struct kobj_attribute *a, char *buf)
{
	struct foxfs_space_info *sinfo = to_space_info(kobj);

	return sysfs_emit(buf, "%llu\n", READ_ONCE(sinfo->chunk_size));
}

/*
 * Store new chunk size in space info. Can be called on a read-only filesystem.
 *
 * If the new chunk size value is larger than 10% of free space it is reduced
 * to match that limit. Alignment must be to 256M and the system chunk size
 * cannot be set.
 */
static ssize_t foxfs_chunk_size_store(struct kobject *kobj,
				      struct kobj_attribute *a,
				      const char *buf, size_t len)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);
	struct foxfs_fs_info *fs_info = to_fs_info(get_foxfs_kobj(kobj));
	char *retptr;
	u64 val;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (!fs_info->fs_devices)
		return -EINVAL;

	if (foxfs_is_zoned(fs_info))
		return -EINVAL;

	/* System block type must not be changed. */
	if (space_info->flags & FOXFS_BLOCK_GROUP_SYSTEM)
		return -EPERM;

	val = memparse(buf, &retptr);
	/* There could be trailing '\n', also catch any typos after the value */
	retptr = skip_spaces(retptr);
	if (*retptr != 0 || val == 0)
		return -EINVAL;

	val = min(val, FOXFS_MAX_DATA_CHUNK_SIZE);

	/* Limit stripe size to 10% of available space. */
	val = min(mult_perc(fs_info->fs_devices->total_rw_bytes, 10), val);

	/* Must be multiple of 256M. */
	val &= ~((u64)SZ_256M - 1);

	/* Must be at least 256M. */
	if (val < SZ_256M)
		return -EINVAL;

	foxfs_update_space_info_chunk_size(space_info, val);

	return len;
}

static ssize_t foxfs_size_classes_show(struct kobject *kobj,
				       struct kobj_attribute *a, char *buf)
{
	struct foxfs_space_info *sinfo = to_space_info(kobj);
	struct foxfs_block_group *bg;
	u32 none = 0;
	u32 small = 0;
	u32 medium = 0;
	u32 large = 0;

	for (int i = 0; i < FOXFS_NR_RAID_TYPES; ++i) {
		down_read(&sinfo->groups_sem);
		list_for_each_entry(bg, &sinfo->block_groups[i], list) {
			if (!foxfs_block_group_should_use_size_class(bg))
				continue;
			switch (bg->size_class) {
			case FOXFS_BG_SZ_NONE:
				none++;
				break;
			case FOXFS_BG_SZ_SMALL:
				small++;
				break;
			case FOXFS_BG_SZ_MEDIUM:
				medium++;
				break;
			case FOXFS_BG_SZ_LARGE:
				large++;
				break;
			}
		}
		up_read(&sinfo->groups_sem);
	}
	return sysfs_emit(buf, "none %u\n"
			       "small %u\n"
			       "medium %u\n"
			       "large %u\n",
			       none, small, medium, large);
}

#ifdef CONFIG_FOXFS_DEBUG
/*
 * Request chunk allocation with current chunk size.
 */
static ssize_t foxfs_force_chunk_alloc_store(struct kobject *kobj,
					     struct kobj_attribute *a,
					     const char *buf, size_t len)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);
	struct foxfs_fs_info *fs_info = to_fs_info(get_foxfs_kobj(kobj));
	struct foxfs_trans_handle *trans;
	bool val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (sb_rdonly(fs_info->sb))
		return -EROFS;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	if (!val)
		return -EINVAL;

	/*
	 * This is unsafe to be called from sysfs context and may cause
	 * unexpected problems.
	 */
	trans = foxfs_start_transaction(fs_info->tree_root, 0);
	if (IS_ERR(trans))
		return PTR_ERR(trans);
	ret = foxfs_force_chunk_alloc(trans, space_info->flags);
	foxfs_end_transaction(trans);

	if (ret == 1)
		return len;

	return -ENOSPC;
}
FOXFS_ATTR_W(space_info, force_chunk_alloc, foxfs_force_chunk_alloc_store);

#endif

SPACE_INFO_ATTR(flags);
SPACE_INFO_ATTR(total_bytes);
SPACE_INFO_ATTR(bytes_used);
SPACE_INFO_ATTR(bytes_pinned);
SPACE_INFO_ATTR(bytes_reserved);
SPACE_INFO_ATTR(bytes_may_use);
SPACE_INFO_ATTR(bytes_readonly);
SPACE_INFO_ATTR(bytes_zone_unusable);
SPACE_INFO_ATTR(disk_used);
SPACE_INFO_ATTR(disk_total);
SPACE_INFO_ATTR(reclaim_count);
SPACE_INFO_ATTR(reclaim_bytes);
SPACE_INFO_ATTR(reclaim_errors);
FOXFS_ATTR_RW(space_info, chunk_size, foxfs_chunk_size_show, foxfs_chunk_size_store);
FOXFS_ATTR(space_info, size_classes, foxfs_size_classes_show);

static ssize_t foxfs_sinfo_bg_reclaim_threshold_show(struct kobject *kobj,
						     struct kobj_attribute *a,
						     char *buf)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);
	ssize_t ret;

	spin_lock(&space_info->lock);
	ret = sysfs_emit(buf, "%d\n", foxfs_calc_reclaim_threshold(space_info));
	spin_unlock(&space_info->lock);
	return ret;
}

static ssize_t foxfs_sinfo_bg_reclaim_threshold_store(struct kobject *kobj,
						      struct kobj_attribute *a,
						      const char *buf, size_t len)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);
	int thresh;
	int ret;

	if (READ_ONCE(space_info->dynamic_reclaim))
		return -EINVAL;

	ret = kstrtoint(buf, 10, &thresh);
	if (ret)
		return ret;

	if (thresh < 0 || thresh > 100)
		return -EINVAL;

	WRITE_ONCE(space_info->bg_reclaim_threshold, thresh);

	return len;
}

FOXFS_ATTR_RW(space_info, bg_reclaim_threshold,
	      foxfs_sinfo_bg_reclaim_threshold_show,
	      foxfs_sinfo_bg_reclaim_threshold_store);

static ssize_t foxfs_sinfo_dynamic_reclaim_show(struct kobject *kobj,
						struct kobj_attribute *a,
						char *buf)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);

	return sysfs_emit(buf, "%d\n", READ_ONCE(space_info->dynamic_reclaim));
}

static ssize_t foxfs_sinfo_dynamic_reclaim_store(struct kobject *kobj,
						 struct kobj_attribute *a,
						 const char *buf, size_t len)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);
	int dynamic_reclaim;
	int ret;

	ret = kstrtoint(buf, 10, &dynamic_reclaim);
	if (ret)
		return ret;

	if (dynamic_reclaim < 0)
		return -EINVAL;

	WRITE_ONCE(space_info->dynamic_reclaim, dynamic_reclaim != 0);

	return len;
}

FOXFS_ATTR_RW(space_info, dynamic_reclaim,
	      foxfs_sinfo_dynamic_reclaim_show,
	      foxfs_sinfo_dynamic_reclaim_store);

static ssize_t foxfs_sinfo_periodic_reclaim_show(struct kobject *kobj,
						struct kobj_attribute *a,
						char *buf)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);

	return sysfs_emit(buf, "%d\n", READ_ONCE(space_info->periodic_reclaim));
}

static ssize_t foxfs_sinfo_periodic_reclaim_store(struct kobject *kobj,
						 struct kobj_attribute *a,
						 const char *buf, size_t len)
{
	struct foxfs_space_info *space_info = to_space_info(kobj);
	int periodic_reclaim;
	int ret;

	ret = kstrtoint(buf, 10, &periodic_reclaim);
	if (ret)
		return ret;

	if (periodic_reclaim < 0)
		return -EINVAL;

	WRITE_ONCE(space_info->periodic_reclaim, periodic_reclaim != 0);

	return len;
}

FOXFS_ATTR_RW(space_info, periodic_reclaim,
	      foxfs_sinfo_periodic_reclaim_show,
	      foxfs_sinfo_periodic_reclaim_store);

/*
 * Allocation information about block group types.
 *
 * Path: /sys/fs/foxfs/<uuid>/allocation/<bg-type>/
 */
static struct attribute *space_info_attrs[] = {
	FOXFS_ATTR_PTR(space_info, flags),
	FOXFS_ATTR_PTR(space_info, total_bytes),
	FOXFS_ATTR_PTR(space_info, bytes_used),
	FOXFS_ATTR_PTR(space_info, bytes_pinned),
	FOXFS_ATTR_PTR(space_info, bytes_reserved),
	FOXFS_ATTR_PTR(space_info, bytes_may_use),
	FOXFS_ATTR_PTR(space_info, bytes_readonly),
	FOXFS_ATTR_PTR(space_info, bytes_zone_unusable),
	FOXFS_ATTR_PTR(space_info, disk_used),
	FOXFS_ATTR_PTR(space_info, disk_total),
	FOXFS_ATTR_PTR(space_info, bg_reclaim_threshold),
	FOXFS_ATTR_PTR(space_info, dynamic_reclaim),
	FOXFS_ATTR_PTR(space_info, chunk_size),
	FOXFS_ATTR_PTR(space_info, size_classes),
	FOXFS_ATTR_PTR(space_info, reclaim_count),
	FOXFS_ATTR_PTR(space_info, reclaim_bytes),
	FOXFS_ATTR_PTR(space_info, reclaim_errors),
	FOXFS_ATTR_PTR(space_info, periodic_reclaim),
#ifdef CONFIG_FOXFS_DEBUG
	FOXFS_ATTR_PTR(space_info, force_chunk_alloc),
#endif
	NULL,
};
ATTRIBUTE_GROUPS(space_info);

static void space_info_release(struct kobject *kobj)
{
	struct foxfs_space_info *sinfo = to_space_info(kobj);
	kfree(sinfo);
}

static const struct kobj_type space_info_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.release = space_info_release,
	.default_groups = space_info_groups,
};

/*
 * Allocation information about block groups.
 *
 * Path: /sys/fs/foxfs/<uuid>/allocation/
 */
static const struct attribute *allocation_attrs[] = {
	FOXFS_ATTR_PTR(allocation, global_rsv_reserved),
	FOXFS_ATTR_PTR(allocation, global_rsv_size),
	NULL,
};

static ssize_t foxfs_label_show(struct kobject *kobj,
				struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	char *label = fs_info->super_copy->label;
	ssize_t ret;

	spin_lock(&fs_info->super_lock);
	ret = sysfs_emit(buf, label[0] ? "%s\n" : "%s", label);
	spin_unlock(&fs_info->super_lock);

	return ret;
}

static ssize_t foxfs_label_store(struct kobject *kobj,
				 struct kobj_attribute *a,
				 const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	size_t p_len;

	if (!fs_info)
		return -EPERM;

	if (sb_rdonly(fs_info->sb))
		return -EROFS;

	/*
	 * p_len is the len until the first occurrence of either
	 * '\n' or '\0'
	 */
	p_len = strcspn(buf, "\n");

	if (p_len >= FOXFS_LABEL_SIZE)
		return -EINVAL;

	spin_lock(&fs_info->super_lock);
	memset(fs_info->super_copy->label, 0, FOXFS_LABEL_SIZE);
	memcpy(fs_info->super_copy->label, buf, p_len);
	spin_unlock(&fs_info->super_lock);

	/*
	 * We don't want to do full transaction commit from inside sysfs
	 */
	set_bit(FOXFS_FS_NEED_TRANS_COMMIT, &fs_info->flags);
	wake_up_process(fs_info->transaction_kthread);

	return len;
}
FOXFS_ATTR_RW(, label, foxfs_label_show, foxfs_label_store);

static ssize_t foxfs_nodesize_show(struct kobject *kobj,
				struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);

	return sysfs_emit(buf, "%u\n", fs_info->nodesize);
}

FOXFS_ATTR(, nodesize, foxfs_nodesize_show);

static ssize_t foxfs_sectorsize_show(struct kobject *kobj,
				struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);

	return sysfs_emit(buf, "%u\n", fs_info->sectorsize);
}

FOXFS_ATTR(, sectorsize, foxfs_sectorsize_show);

static ssize_t foxfs_commit_stats_show(struct kobject *kobj,
				       struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	u64 now = ktime_get_ns();
	u64 start_time = fs_info->commit_stats.critical_section_start_time;
	u64 pending = 0;

	if (start_time)
		pending = now - start_time;

	return sysfs_emit(buf,
		"commits %llu\n"
		"cur_commit_ms %llu\n"
		"last_commit_ms %llu\n"
		"max_commit_ms %llu\n"
		"total_commit_ms %llu\n",
		fs_info->commit_stats.commit_count,
		div_u64(pending, NSEC_PER_MSEC),
		div_u64(fs_info->commit_stats.last_commit_dur, NSEC_PER_MSEC),
		div_u64(fs_info->commit_stats.max_commit_dur, NSEC_PER_MSEC),
		div_u64(fs_info->commit_stats.total_commit_dur, NSEC_PER_MSEC));
}

static ssize_t foxfs_commit_stats_store(struct kobject *kobj,
					struct kobj_attribute *a,
					const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	unsigned long val;
	int ret;

	if (!fs_info)
		return -EPERM;

	if (!capable(CAP_SYS_RESOURCE))
		return -EPERM;

	ret = kstrtoul(buf, 10, &val);
	if (ret)
		return ret;
	if (val)
		return -EINVAL;

	WRITE_ONCE(fs_info->commit_stats.max_commit_dur, 0);

	return len;
}
FOXFS_ATTR_RW(, commit_stats, foxfs_commit_stats_show, foxfs_commit_stats_store);

static ssize_t foxfs_clone_alignment_show(struct kobject *kobj,
				struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);

	return sysfs_emit(buf, "%u\n", fs_info->sectorsize);
}

FOXFS_ATTR(, clone_alignment, foxfs_clone_alignment_show);

static ssize_t quota_override_show(struct kobject *kobj,
				   struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	int quota_override;

	quota_override = test_bit(FOXFS_FS_QUOTA_OVERRIDE, &fs_info->flags);
	return sysfs_emit(buf, "%d\n", quota_override);
}

static ssize_t quota_override_store(struct kobject *kobj,
				    struct kobj_attribute *a,
				    const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	unsigned long knob;
	int ret;

	if (!fs_info)
		return -EPERM;

	if (!capable(CAP_SYS_RESOURCE))
		return -EPERM;

	ret = kstrtoul(buf, 10, &knob);
	if (ret)
		return ret;
	if (knob > 1)
		return -EINVAL;

	assign_bit(FOXFS_FS_QUOTA_OVERRIDE, &fs_info->flags, knob);

	return len;
}

FOXFS_ATTR_RW(, quota_override, quota_override_show, quota_override_store);

static ssize_t foxfs_metadata_uuid_show(struct kobject *kobj,
				struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);

	return sysfs_emit(buf, "%pU\n", fs_info->fs_devices->metadata_uuid);
}

FOXFS_ATTR(, metadata_uuid, foxfs_metadata_uuid_show);

static ssize_t foxfs_checksum_show(struct kobject *kobj,
				   struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	u16 csum_type = foxfs_super_csum_type(fs_info->super_copy);
	const char *csum_name = foxfs_super_csum_name(csum_type);

	return sysfs_emit(buf, "%s (%s-lib)\n", csum_name, csum_name);
}

FOXFS_ATTR(, checksum, foxfs_checksum_show);

static ssize_t foxfs_exclusive_operation_show(struct kobject *kobj,
		struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	const char *str;

	switch (READ_ONCE(fs_info->exclusive_operation)) {
		case  FOXFS_EXCLOP_NONE:
			str = "none\n";
			break;
		case FOXFS_EXCLOP_BALANCE:
			str = "balance\n";
			break;
		case FOXFS_EXCLOP_BALANCE_PAUSED:
			str = "balance paused\n";
			break;
		case FOXFS_EXCLOP_DEV_ADD:
			str = "device add\n";
			break;
		case FOXFS_EXCLOP_DEV_REMOVE:
			str = "device remove\n";
			break;
		case FOXFS_EXCLOP_DEV_REPLACE:
			str = "device replace\n";
			break;
		case FOXFS_EXCLOP_RESIZE:
			str = "resize\n";
			break;
		case FOXFS_EXCLOP_SWAP_ACTIVATE:
			str = "swap activate\n";
			break;
		default:
			str = "UNKNOWN\n";
			break;
	}
	return sysfs_emit(buf, "%s", str);
}
FOXFS_ATTR(, exclusive_operation, foxfs_exclusive_operation_show);

static ssize_t foxfs_generation_show(struct kobject *kobj,
				     struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);

	return sysfs_emit(buf, "%llu\n", foxfs_get_fs_generation(fs_info));
}
FOXFS_ATTR(, generation, foxfs_generation_show);

static ssize_t foxfs_temp_fsid_show(struct kobject *kobj,
				    struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);

	return sysfs_emit(buf, "%d\n", fs_info->fs_devices->temp_fsid);
}
FOXFS_ATTR(, temp_fsid, foxfs_temp_fsid_show);

static const char *foxfs_read_policy_name[] = {
	"pid",
#ifdef CONFIG_FOXFS_EXPERIMENTAL
	"round-robin",
	"devid",
#endif
};

#ifdef CONFIG_FOXFS_EXPERIMENTAL

/* Global module configuration parameters. */
static char *read_policy;
char *foxfs_get_mod_read_policy(void)
{
	return read_policy;
}

/* Set perms to 0, disable /sys/module/foxfs/parameters/read_policy interface. */
module_param(read_policy, charp, 0);
MODULE_PARM_DESC(read_policy,
"Global read policy: pid (default), round-robin[:<min_contig_read>], devid[:<devid>]");
#endif

int foxfs_read_policy_to_enum(const char *str, s64 *value_ret)
{
	char param[32];
	char __maybe_unused *value_str;

	if (!str || strlen(str) == 0)
		return 0;

	strscpy(param, str);

#ifdef CONFIG_FOXFS_EXPERIMENTAL
	/* Separate value from input in policy:value format. */
	value_str = strchr(param, ':');
	if (value_str) {
		char *retptr;

		*value_str = 0;
		value_str++;
		if (!value_ret)
			return -EINVAL;

		*value_ret = memparse(value_str, &retptr);
		/* There could be any trailing typos after the value. */
		retptr = skip_spaces(retptr);
		if (*retptr != 0 || *value_ret <= 0)
			return -EINVAL;
	}
#endif

	return sysfs_match_string(foxfs_read_policy_name, param);
}

#ifdef CONFIG_FOXFS_EXPERIMENTAL
int __init foxfs_read_policy_init(void)
{
	s64 value;

	if (foxfs_read_policy_to_enum(read_policy, &value) == -EINVAL) {
		foxfs_err(NULL, "invalid read policy or value %s", read_policy);
		return -EINVAL;
	}

	return 0;
}
#endif

static ssize_t foxfs_read_policy_show(struct kobject *kobj,
				      struct kobj_attribute *a, char *buf)
{
	struct foxfs_fs_devices *fs_devices = to_fs_devs(kobj);
	const enum foxfs_read_policy policy = READ_ONCE(fs_devices->read_policy);
	ssize_t ret = 0;
	int i;

	for (i = 0; i < FOXFS_NR_READ_POLICY; i++) {
		if (ret != 0)
			ret += sysfs_emit_at(buf, ret, " ");

		if (i == policy)
			ret += sysfs_emit_at(buf, ret, "[");

		ret += sysfs_emit_at(buf, ret, "%s", foxfs_read_policy_name[i]);

#ifdef CONFIG_FOXFS_EXPERIMENTAL
		if (i == FOXFS_READ_POLICY_RR)
			ret += sysfs_emit_at(buf, ret, ":%u",
					     READ_ONCE(fs_devices->rr_min_contig_read));

		if (i == FOXFS_READ_POLICY_DEVID)
			ret += sysfs_emit_at(buf, ret, ":%llu",
					     READ_ONCE(fs_devices->read_devid));
#endif
		if (i == policy)
			ret += sysfs_emit_at(buf, ret, "]");
	}

	ret += sysfs_emit_at(buf, ret, "\n");

	return ret;
}

static ssize_t foxfs_read_policy_store(struct kobject *kobj,
				       struct kobj_attribute *a,
				       const char *buf, size_t len)
{
	struct foxfs_fs_devices *fs_devices = to_fs_devs(kobj);
	int index;
	s64 value = -1;

	index = foxfs_read_policy_to_enum(buf, &value);
	if (index < 0)
		return -EINVAL;

#ifdef CONFIG_FOXFS_EXPERIMENTAL
	/* If moving from RR then disable collecting fs stats. */
	if (fs_devices->read_policy == FOXFS_READ_POLICY_RR && index != FOXFS_READ_POLICY_RR)
		fs_devices->collect_fs_stats = false;

	if (index == FOXFS_READ_POLICY_RR) {
		if (value != -1) {
			const u32 sectorsize = fs_devices->fs_info->sectorsize;

			if (!IS_ALIGNED(value, sectorsize)) {
				u64 temp_value = round_up(value, sectorsize);

				foxfs_debug(fs_devices->fs_info,
"read_policy: min contig read %lld should be multiple of sectorsize %u, rounded to %llu",
					  value, sectorsize, temp_value);
				value = temp_value;
			}
		} else {
			value = FOXFS_DEFAULT_RR_MIN_CONTIG_READ;
		}

		if (index != READ_ONCE(fs_devices->read_policy) ||
		    value != READ_ONCE(fs_devices->rr_min_contig_read)) {
			WRITE_ONCE(fs_devices->read_policy, index);
			WRITE_ONCE(fs_devices->rr_min_contig_read, value);

			foxfs_info(fs_devices->fs_info, "read policy set to '%s:%lld'",
				   foxfs_read_policy_name[index], value);
		}

		fs_devices->collect_fs_stats = true;

		return len;
	}

	if (index == FOXFS_READ_POLICY_DEVID) {
		if (value != -1) {
			FOXFS_DEV_LOOKUP_ARGS(args);

			/* Validate input devid. */
			args.devid = value;
			if (foxfs_find_device(fs_devices, &args) == NULL)
				return -EINVAL;
		} else {
			/* Set default devid to the devid of the latest device. */
			value = fs_devices->latest_dev->devid;
		}

		if (index != READ_ONCE(fs_devices->read_policy) ||
		    value != READ_ONCE(fs_devices->read_devid)) {
			WRITE_ONCE(fs_devices->read_policy, index);
			WRITE_ONCE(fs_devices->read_devid, value);

			foxfs_info(fs_devices->fs_info, "read policy set to '%s:%llu'",
				   foxfs_read_policy_name[index], value);
		}

		return len;
	}
#endif
	if (index != READ_ONCE(fs_devices->read_policy)) {
		WRITE_ONCE(fs_devices->read_policy, index);
		foxfs_info(fs_devices->fs_info, "read policy set to '%s'",
			   foxfs_read_policy_name[index]);
	}

	return len;
}
FOXFS_ATTR_RW(, read_policy, foxfs_read_policy_show, foxfs_read_policy_store);

static ssize_t foxfs_bg_reclaim_threshold_show(struct kobject *kobj,
					       struct kobj_attribute *a,
					       char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);

	return sysfs_emit(buf, "%d\n", READ_ONCE(fs_info->bg_reclaim_threshold));
}

static ssize_t foxfs_bg_reclaim_threshold_store(struct kobject *kobj,
						struct kobj_attribute *a,
						const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = to_fs_info(kobj);
	int thresh;
	int ret;

	ret = kstrtoint(buf, 10, &thresh);
	if (ret)
		return ret;

#ifdef CONFIG_FOXFS_DEBUG
	if (thresh != 0 && (thresh > 100))
		return -EINVAL;
#else
	if (thresh != 0 && (thresh <= 50 || thresh > 100))
		return -EINVAL;
#endif

	WRITE_ONCE(fs_info->bg_reclaim_threshold, thresh);

	return len;
}
FOXFS_ATTR_RW(, bg_reclaim_threshold, foxfs_bg_reclaim_threshold_show,
	      foxfs_bg_reclaim_threshold_store);

/*
 * Per-filesystem information and stats.
 *
 * Path: /sys/fs/foxfs/<uuid>/
 */
static const struct attribute *foxfs_attrs[] = {
	FOXFS_ATTR_PTR(, label),
	FOXFS_ATTR_PTR(, nodesize),
	FOXFS_ATTR_PTR(, sectorsize),
	FOXFS_ATTR_PTR(, clone_alignment),
	FOXFS_ATTR_PTR(, quota_override),
	FOXFS_ATTR_PTR(, metadata_uuid),
	FOXFS_ATTR_PTR(, checksum),
	FOXFS_ATTR_PTR(, exclusive_operation),
	FOXFS_ATTR_PTR(, generation),
	FOXFS_ATTR_PTR(, read_policy),
	FOXFS_ATTR_PTR(, bg_reclaim_threshold),
	FOXFS_ATTR_PTR(, commit_stats),
	FOXFS_ATTR_PTR(, temp_fsid),
	NULL,
};

static void foxfs_release_fsid_kobj(struct kobject *kobj)
{
	struct foxfs_fs_devices *fs_devs = to_fs_devs(kobj);

	memset(&fs_devs->fsid_kobj, 0, sizeof(struct kobject));
	complete(&fs_devs->kobj_unregister);
}

static const struct kobj_type foxfs_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.release	= foxfs_release_fsid_kobj,
};

static inline struct foxfs_fs_devices *to_fs_devs(struct kobject *kobj)
{
	if (kobj->ktype != &foxfs_ktype)
		return NULL;
	return container_of(kobj, struct foxfs_fs_devices, fsid_kobj);
}

static inline struct foxfs_fs_info *to_fs_info(struct kobject *kobj)
{
	if (kobj->ktype != &foxfs_ktype)
		return NULL;
	return to_fs_devs(kobj)->fs_info;
}

static struct kobject *get_foxfs_kobj(struct kobject *kobj)
{
	while (kobj) {
		if (kobj->ktype == &foxfs_ktype)
			return kobj;
		kobj = kobj->parent;
	}
	return NULL;
}

#define NUM_FEATURE_BITS 64
#define FOXFS_FEATURE_NAME_MAX 13
static char foxfs_unknown_feature_names[FEAT_MAX][NUM_FEATURE_BITS][FOXFS_FEATURE_NAME_MAX];
static struct foxfs_feature_attr foxfs_feature_attrs[FEAT_MAX][NUM_FEATURE_BITS];

static_assert(ARRAY_SIZE(foxfs_unknown_feature_names) ==
	      ARRAY_SIZE(foxfs_feature_attrs));
static_assert(ARRAY_SIZE(foxfs_unknown_feature_names[0]) ==
	      ARRAY_SIZE(foxfs_feature_attrs[0]));

static const u64 supported_feature_masks[FEAT_MAX] = {
	[FEAT_COMPAT]    = FOXFS_FEATURE_COMPAT_SUPP,
	[FEAT_COMPAT_RO] = FOXFS_FEATURE_COMPAT_RO_SUPP,
	[FEAT_INCOMPAT]  = FOXFS_FEATURE_INCOMPAT_SUPP,
};

static int addrm_unknown_feature_attrs(struct foxfs_fs_info *fs_info, bool add)
{
	int set;

	for (set = 0; set < FEAT_MAX; set++) {
		int i;
		struct attribute *attrs[2];
		struct attribute_group agroup = {
			.name = "features",
			.attrs = attrs,
		};
		u64 features = get_features(fs_info, set);
		features &= ~supported_feature_masks[set];

		if (!features)
			continue;

		attrs[1] = NULL;
		for (i = 0; i < NUM_FEATURE_BITS; i++) {
			struct foxfs_feature_attr *fa;

			if (!(features & (1ULL << i)))
				continue;

			fa = &foxfs_feature_attrs[set][i];
			attrs[0] = &fa->kobj_attr.attr;
			if (add) {
				int ret;
				ret = sysfs_merge_group(&fs_info->fs_devices->fsid_kobj,
							&agroup);
				if (ret)
					return ret;
			} else
				sysfs_unmerge_group(&fs_info->fs_devices->fsid_kobj,
						    &agroup);
		}

	}
	return 0;
}

static void __foxfs_sysfs_remove_fsid(struct foxfs_fs_devices *fs_devs)
{
	if (fs_devs->devinfo_kobj) {
		kobject_del(fs_devs->devinfo_kobj);
		kobject_put(fs_devs->devinfo_kobj);
		fs_devs->devinfo_kobj = NULL;
	}

	if (fs_devs->devices_kobj) {
		kobject_del(fs_devs->devices_kobj);
		kobject_put(fs_devs->devices_kobj);
		fs_devs->devices_kobj = NULL;
	}

	if (fs_devs->fsid_kobj.state_initialized) {
		kobject_del(&fs_devs->fsid_kobj);
		kobject_put(&fs_devs->fsid_kobj);
		wait_for_completion(&fs_devs->kobj_unregister);
	}
}

/* when fs_devs is NULL it will remove all fsid kobject */
void foxfs_sysfs_remove_fsid(struct foxfs_fs_devices *fs_devs)
{
	struct list_head *fs_uuids = foxfs_get_fs_uuids();

	if (fs_devs) {
		__foxfs_sysfs_remove_fsid(fs_devs);
		return;
	}

	list_for_each_entry(fs_devs, fs_uuids, fs_list) {
		__foxfs_sysfs_remove_fsid(fs_devs);
	}
}

static void foxfs_sysfs_remove_fs_devices(struct foxfs_fs_devices *fs_devices)
{
	struct foxfs_device *device;
	struct foxfs_fs_devices *seed;

	list_for_each_entry(device, &fs_devices->devices, dev_list)
		foxfs_sysfs_remove_device(device);

	list_for_each_entry(seed, &fs_devices->seed_list, seed_list) {
		list_for_each_entry(device, &seed->devices, dev_list)
			foxfs_sysfs_remove_device(device);
	}
}

void foxfs_sysfs_remove_mounted(struct foxfs_fs_info *fs_info)
{
	struct kobject *fsid_kobj = &fs_info->fs_devices->fsid_kobj;

	sysfs_remove_link(fsid_kobj, "bdi");

	if (fs_info->space_info_kobj) {
		sysfs_remove_files(fs_info->space_info_kobj, allocation_attrs);
		kobject_del(fs_info->space_info_kobj);
		kobject_put(fs_info->space_info_kobj);
	}
	if (fs_info->discard_kobj) {
		sysfs_remove_files(fs_info->discard_kobj, discard_attrs);
		kobject_del(fs_info->discard_kobj);
		kobject_put(fs_info->discard_kobj);
	}
#ifdef CONFIG_FOXFS_DEBUG
	if (fs_info->debug_kobj) {
		sysfs_remove_files(fs_info->debug_kobj, foxfs_debug_mount_attrs);
		kobject_del(fs_info->debug_kobj);
		kobject_put(fs_info->debug_kobj);
	}
#endif
	addrm_unknown_feature_attrs(fs_info, false);
	sysfs_remove_group(fsid_kobj, &foxfs_feature_attr_group);
	sysfs_remove_files(fsid_kobj, foxfs_attrs);
	foxfs_sysfs_remove_fs_devices(fs_info->fs_devices);
}

static const char * const foxfs_feature_set_names[FEAT_MAX] = {
	[FEAT_COMPAT]	 = "compat",
	[FEAT_COMPAT_RO] = "compat_ro",
	[FEAT_INCOMPAT]	 = "incompat",
};

const char *foxfs_feature_set_name(enum foxfs_feature_set set)
{
	return foxfs_feature_set_names[set];
}

char *foxfs_printable_features(enum foxfs_feature_set set, u64 flags)
{
	size_t bufsize = 4096; /* safe max, 64 names * 64 bytes */
	int len = 0;
	int i;
	char *str;

	str = kmalloc(bufsize, GFP_KERNEL);
	if (!str)
		return str;

	for (i = 0; i < ARRAY_SIZE(foxfs_feature_attrs[set]); i++) {
		const char *name;

		if (!(flags & (1ULL << i)))
			continue;

		name = foxfs_feature_attrs[set][i].kobj_attr.attr.name;
		len += scnprintf(str + len, bufsize - len, "%s%s",
				len ? "," : "", name);
	}

	return str;
}

static void init_feature_attrs(void)
{
	struct foxfs_feature_attr *fa;
	int set, i;

	memset(foxfs_feature_attrs, 0, sizeof(foxfs_feature_attrs));
	memset(foxfs_unknown_feature_names, 0,
	       sizeof(foxfs_unknown_feature_names));

	for (i = 0; foxfs_supported_feature_attrs[i]; i++) {
		struct foxfs_feature_attr *sfa;
		struct attribute *a = foxfs_supported_feature_attrs[i];
		int bit;
		sfa = attr_to_foxfs_feature_attr(a);
		bit = ilog2(sfa->feature_bit);
		fa = &foxfs_feature_attrs[sfa->feature_set][bit];

		fa->kobj_attr.attr.name = sfa->kobj_attr.attr.name;
	}

	for (set = 0; set < FEAT_MAX; set++) {
		for (i = 0; i < ARRAY_SIZE(foxfs_feature_attrs[set]); i++) {
			char *name = foxfs_unknown_feature_names[set][i];
			fa = &foxfs_feature_attrs[set][i];

			if (fa->kobj_attr.attr.name)
				continue;

			snprintf(name, FOXFS_FEATURE_NAME_MAX, "%s:%u",
				 foxfs_feature_set_names[set], i);

			fa->kobj_attr.attr.name = name;
			fa->kobj_attr.attr.mode = S_IRUGO;
			fa->feature_set = set;
			fa->feature_bit = 1ULL << i;
		}
	}
}

/*
 * Create a sysfs entry for a given block group type at path
 * /sys/fs/foxfs/UUID/allocation/data/TYPE
 */
void foxfs_sysfs_add_block_group_type(struct foxfs_block_group *cache)
{
	struct foxfs_fs_info *fs_info = cache->fs_info;
	struct foxfs_space_info *space_info = cache->space_info;
	struct raid_kobject *rkobj;
	const int index = foxfs_bg_flags_to_raid_index(cache->flags);
	unsigned int nofs_flag;
	int ret;

	/*
	 * Setup a NOFS context because kobject_add(), deep in its call chain,
	 * does GFP_KERNEL allocations, and we are often called in a context
	 * where if reclaim is triggered we can deadlock (we are either holding
	 * a transaction handle or some lock required for a transaction
	 * commit).
	 */
	nofs_flag = memalloc_nofs_save();

	rkobj = kzalloc_obj(*rkobj, GFP_NOFS);
	if (!rkobj) {
		memalloc_nofs_restore(nofs_flag);
		foxfs_warn(cache->fs_info,
				"couldn't alloc memory for raid level kobject");
		return;
	}

	rkobj->flags = cache->flags;
	kobject_init(&rkobj->kobj, &foxfs_raid_ktype);

	/*
	 * We call this either on mount, or if we've created a block group for a
	 * new index type while running (i.e. when restriping).  The running
	 * case is tricky because we could race with other threads, so we need
	 * to have this check to make sure we didn't already init the kobject.
	 *
	 * We don't have to protect on the free side because it only happens on
	 * unmount.
	 */
	spin_lock(&space_info->lock);
	if (space_info->block_group_kobjs[index]) {
		spin_unlock(&space_info->lock);
		kobject_put(&rkobj->kobj);
		memalloc_nofs_restore(nofs_flag);
		return;
	} else {
		space_info->block_group_kobjs[index] = &rkobj->kobj;
	}
	spin_unlock(&space_info->lock);

	ret = kobject_add(&rkobj->kobj, &space_info->kobj, "%s",
			  foxfs_bg_type_to_raid_name(rkobj->flags));
	memalloc_nofs_restore(nofs_flag);
	if (ret) {
		spin_lock(&space_info->lock);
		space_info->block_group_kobjs[index] = NULL;
		spin_unlock(&space_info->lock);
		kobject_put(&rkobj->kobj);
		foxfs_warn(fs_info,
			"failed to add kobject for block cache, ignoring");
		return;
	}
}

/*
 * Remove sysfs directories for all block group types of a given space info and
 * the space info as well
 */
void foxfs_sysfs_remove_space_info(struct foxfs_space_info *space_info)
{
	int i;

	for (i = 0; i < FOXFS_NR_RAID_TYPES; i++) {
		struct kobject *kobj;

		kobj = space_info->block_group_kobjs[i];
		space_info->block_group_kobjs[i] = NULL;
		if (kobj) {
			kobject_del(kobj);
			kobject_put(kobj);
		}
	}
	kobject_del(&space_info->kobj);
	kobject_put(&space_info->kobj);
}

static const char *alloc_name(struct foxfs_space_info *space_info)
{
	u64 flags = space_info->flags;

	switch (flags) {
	case FOXFS_BLOCK_GROUP_METADATA | FOXFS_BLOCK_GROUP_DATA:
		return "mixed";
	case FOXFS_BLOCK_GROUP_METADATA:
		switch (space_info->subgroup_id) {
		case FOXFS_SUB_GROUP_PRIMARY:
			return "metadata";
		case FOXFS_SUB_GROUP_TREELOG:
			return "metadata-treelog";
		default:
			WARN_ON_ONCE(1);
			return "metadata (unknown sub-group)";
		}
	case FOXFS_BLOCK_GROUP_DATA:
		switch (space_info->subgroup_id) {
		case FOXFS_SUB_GROUP_PRIMARY:
			return "data";
		case FOXFS_SUB_GROUP_DATA_RELOC:
			return "data-reloc";
		default:
			WARN_ON_ONCE(1);
			return "data (unknown sub-group)";
		}
	case FOXFS_BLOCK_GROUP_SYSTEM:
		ASSERT(space_info->subgroup_id == FOXFS_SUB_GROUP_PRIMARY);
		return "system";
	case FOXFS_BLOCK_GROUP_METADATA_REMAP:
		return "metadata-remap";
	default:
		WARN_ON(1);
		return "invalid-combination";
	}
}

/*
 * Create a sysfs entry for a space info type at path
 * /sys/fs/foxfs/UUID/allocation/TYPE
 */
int foxfs_sysfs_add_space_info_type(struct foxfs_space_info *space_info)
{
	int ret;

	ret = kobject_init_and_add(&space_info->kobj, &space_info_ktype,
				   space_info->fs_info->space_info_kobj, "%s",
				   alloc_name(space_info));
	if (ret) {
		kobject_put(&space_info->kobj);
		return ret;
	}

	return 0;
}

void foxfs_sysfs_remove_device(struct foxfs_device *device)
{
	struct kobject *devices_kobj;

	/*
	 * Seed fs_devices devices_kobj aren't used, fetch kobject from the
	 * fs_info::fs_devices.
	 */
	devices_kobj = device->fs_info->fs_devices->devices_kobj;
	ASSERT(devices_kobj);

	if (device->bdev)
		sysfs_remove_link(devices_kobj, bdev_kobj(device->bdev)->name);

	if (device->devid_kobj.state_initialized) {
		kobject_del(&device->devid_kobj);
		kobject_put(&device->devid_kobj);
		wait_for_completion(&device->kobj_unregister);
	}
}

static ssize_t foxfs_devinfo_in_fs_metadata_show(struct kobject *kobj,
					         struct kobj_attribute *a,
					         char *buf)
{
	int val;
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	val = !!test_bit(FOXFS_DEV_STATE_IN_FS_METADATA, &device->dev_state);

	return sysfs_emit(buf, "%d\n", val);
}
FOXFS_ATTR(devid, in_fs_metadata, foxfs_devinfo_in_fs_metadata_show);

static ssize_t foxfs_devinfo_missing_show(struct kobject *kobj,
					struct kobj_attribute *a, char *buf)
{
	int val;
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	val = !!test_bit(FOXFS_DEV_STATE_MISSING, &device->dev_state);

	return sysfs_emit(buf, "%d\n", val);
}
FOXFS_ATTR(devid, missing, foxfs_devinfo_missing_show);

static ssize_t foxfs_devinfo_replace_target_show(struct kobject *kobj,
					         struct kobj_attribute *a,
					         char *buf)
{
	int val;
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	val = !!test_bit(FOXFS_DEV_STATE_REPLACE_TGT, &device->dev_state);

	return sysfs_emit(buf, "%d\n", val);
}
FOXFS_ATTR(devid, replace_target, foxfs_devinfo_replace_target_show);

static ssize_t foxfs_devinfo_scrub_speed_max_show(struct kobject *kobj,
					     struct kobj_attribute *a,
					     char *buf)
{
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	return sysfs_emit(buf, "%llu\n", READ_ONCE(device->scrub_speed_max));
}

static ssize_t foxfs_devinfo_scrub_speed_max_store(struct kobject *kobj,
					      struct kobj_attribute *a,
					      const char *buf, size_t len)
{
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);
	char *endptr;
	unsigned long long limit;

	limit = memparse(buf, &endptr);
	/* There could be trailing '\n', also catch any typos after the value. */
	endptr = skip_spaces(endptr);
	if (*endptr != 0)
		return -EINVAL;
	WRITE_ONCE(device->scrub_speed_max, limit);
	return len;
}
FOXFS_ATTR_RW(devid, scrub_speed_max, foxfs_devinfo_scrub_speed_max_show,
	      foxfs_devinfo_scrub_speed_max_store);

static ssize_t foxfs_devinfo_writeable_show(struct kobject *kobj,
					    struct kobj_attribute *a, char *buf)
{
	int val;
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	val = !!test_bit(FOXFS_DEV_STATE_WRITEABLE, &device->dev_state);

	return sysfs_emit(buf, "%d\n", val);
}
FOXFS_ATTR(devid, writeable, foxfs_devinfo_writeable_show);

static ssize_t foxfs_devinfo_fsid_show(struct kobject *kobj,
				       struct kobj_attribute *a, char *buf)
{
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	return sysfs_emit(buf, "%pU\n", device->fs_devices->fsid);
}
FOXFS_ATTR(devid, fsid, foxfs_devinfo_fsid_show);

static ssize_t foxfs_devinfo_error_stats_show(struct kobject *kobj,
		struct kobj_attribute *a, char *buf)
{
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	if (!device->dev_stats_valid)
		return sysfs_emit(buf, "invalid\n");

	/*
	 * Print all at once so we get a snapshot of all values from the same
	 * time. Keep them in sync and in order of definition of
	 * foxfs_dev_stat_values.
	 */
	return sysfs_emit(buf,
		"write_errs %d\n"
		"read_errs %d\n"
		"flush_errs %d\n"
		"corruption_errs %d\n"
		"generation_errs %d\n",
		foxfs_dev_stat_read(device, FOXFS_DEV_STAT_WRITE_ERRS),
		foxfs_dev_stat_read(device, FOXFS_DEV_STAT_READ_ERRS),
		foxfs_dev_stat_read(device, FOXFS_DEV_STAT_FLUSH_ERRS),
		foxfs_dev_stat_read(device, FOXFS_DEV_STAT_CORRUPTION_ERRS),
		foxfs_dev_stat_read(device, FOXFS_DEV_STAT_GENERATION_ERRS));
}
FOXFS_ATTR(devid, error_stats, foxfs_devinfo_error_stats_show);

/*
 * Information about one device.
 *
 * Path: /sys/fs/foxfs/<uuid>/devinfo/<devid>/
 */
static struct attribute *devid_attrs[] = {
	FOXFS_ATTR_PTR(devid, error_stats),
	FOXFS_ATTR_PTR(devid, fsid),
	FOXFS_ATTR_PTR(devid, in_fs_metadata),
	FOXFS_ATTR_PTR(devid, missing),
	FOXFS_ATTR_PTR(devid, replace_target),
	FOXFS_ATTR_PTR(devid, scrub_speed_max),
	FOXFS_ATTR_PTR(devid, writeable),
	NULL
};
ATTRIBUTE_GROUPS(devid);

static void foxfs_release_devid_kobj(struct kobject *kobj)
{
	struct foxfs_device *device = container_of(kobj, struct foxfs_device,
						   devid_kobj);

	memset(&device->devid_kobj, 0, sizeof(struct kobject));
	complete(&device->kobj_unregister);
}

static const struct kobj_type devid_ktype = {
	.sysfs_ops	= &kobj_sysfs_ops,
	.default_groups = devid_groups,
	.release	= foxfs_release_devid_kobj,
};

int foxfs_sysfs_add_device(struct foxfs_device *device)
{
	int ret;
	unsigned int nofs_flag;
	struct kobject *devices_kobj;
	struct kobject *devinfo_kobj;

	/*
	 * Make sure we use the fs_info::fs_devices to fetch the kobjects even
	 * for the seed fs_devices
	 */
	devices_kobj = device->fs_info->fs_devices->devices_kobj;
	devinfo_kobj = device->fs_info->fs_devices->devinfo_kobj;
	ASSERT(devices_kobj);
	ASSERT(devinfo_kobj);

	nofs_flag = memalloc_nofs_save();

	if (device->bdev) {
		struct kobject *disk_kobj = bdev_kobj(device->bdev);

		ret = sysfs_create_link(devices_kobj, disk_kobj, disk_kobj->name);
		if (ret) {
			foxfs_warn(device->fs_info,
				"creating sysfs device link for devid %llu failed: %d",
				device->devid, ret);
			goto out;
		}
	}

	init_completion(&device->kobj_unregister);
	ret = kobject_init_and_add(&device->devid_kobj, &devid_ktype,
				   devinfo_kobj, "%llu", device->devid);
	if (ret) {
		if (device->bdev)
			sysfs_remove_link(devices_kobj,
					  bdev_kobj(device->bdev)->name);
		kobject_put(&device->devid_kobj);
		foxfs_warn(device->fs_info,
			   "devinfo init for devid %llu failed: %d",
			   device->devid, ret);
	}

out:
	memalloc_nofs_restore(nofs_flag);
	return ret;
}

static int foxfs_sysfs_add_fs_devices(struct foxfs_fs_devices *fs_devices)
{
	int ret;
	struct foxfs_device *device;
	struct foxfs_fs_devices *seed;

	list_for_each_entry(device, &fs_devices->devices, dev_list) {
		ret = foxfs_sysfs_add_device(device);
		if (ret)
			goto fail;
	}

	list_for_each_entry(seed, &fs_devices->seed_list, seed_list) {
		list_for_each_entry(device, &seed->devices, dev_list) {
			ret = foxfs_sysfs_add_device(device);
			if (ret)
				goto fail;
		}
	}

	return 0;

fail:
	foxfs_sysfs_remove_fs_devices(fs_devices);
	return ret;
}

void foxfs_kobject_uevent(struct block_device *bdev, enum kobject_action action)
{
	int ret;

	ret = kobject_uevent(&disk_to_dev(bdev->bd_disk)->kobj, action);
	if (ret)
		foxfs_warn(NULL, "sending event %d to kobject: '%s' (%p): failed",
			action, kobject_name(&disk_to_dev(bdev->bd_disk)->kobj),
			&disk_to_dev(bdev->bd_disk)->kobj);
}

void foxfs_sysfs_update_sprout_fsid(struct foxfs_fs_devices *fs_devices)

{
	char fsid_buf[FOXFS_UUID_UNPARSED_SIZE];

	/*
	 * Sprouting changes fsid of the mounted filesystem, rename the fsid
	 * directory
	 */
	snprintf(fsid_buf, FOXFS_UUID_UNPARSED_SIZE, "%pU", fs_devices->fsid);
	if (kobject_rename(&fs_devices->fsid_kobj, fsid_buf))
		foxfs_warn(fs_devices->fs_info,
				"sysfs: failed to create fsid for sprout");
}

void foxfs_sysfs_update_devid(struct foxfs_device *device)
{
	char tmp[24];

	snprintf(tmp, sizeof(tmp), "%llu", device->devid);

	if (kobject_rename(&device->devid_kobj, tmp))
		foxfs_warn(device->fs_devices->fs_info,
			   "sysfs: failed to update devid for %llu",
			   device->devid);
}

/* /sys/fs/foxfs/ entry */
static struct kset *foxfs_kset;

/*
 * Creates:
 *		/sys/fs/foxfs/UUID
 *
 * Can be called by the device discovery thread.
 */
int foxfs_sysfs_add_fsid(struct foxfs_fs_devices *fs_devs)
{
	int ret;

	init_completion(&fs_devs->kobj_unregister);
	fs_devs->fsid_kobj.kset = foxfs_kset;
	ret = kobject_init_and_add(&fs_devs->fsid_kobj, &foxfs_ktype, NULL,
				   "%pU", fs_devs->fsid);
	if (ret) {
		kobject_put(&fs_devs->fsid_kobj);
		return ret;
	}

	fs_devs->devices_kobj = kobject_create_and_add("devices",
						       &fs_devs->fsid_kobj);
	if (!fs_devs->devices_kobj) {
		foxfs_err(fs_devs->fs_info,
			  "failed to init sysfs device interface");
		foxfs_sysfs_remove_fsid(fs_devs);
		return -ENOMEM;
	}

	fs_devs->devinfo_kobj = kobject_create_and_add("devinfo",
						       &fs_devs->fsid_kobj);
	if (!fs_devs->devinfo_kobj) {
		foxfs_err(fs_devs->fs_info,
			  "failed to init sysfs devinfo kobject");
		foxfs_sysfs_remove_fsid(fs_devs);
		return -ENOMEM;
	}

	return 0;
}

int foxfs_sysfs_add_mounted(struct foxfs_fs_info *fs_info)
{
	int ret;
	struct foxfs_fs_devices *fs_devs = fs_info->fs_devices;
	struct kobject *fsid_kobj = &fs_devs->fsid_kobj;

	ret = foxfs_sysfs_add_fs_devices(fs_devs);
	if (ret)
		return ret;

	ret = sysfs_create_files(fsid_kobj, foxfs_attrs);
	if (ret) {
		foxfs_sysfs_remove_fs_devices(fs_devs);
		return ret;
	}

	ret = sysfs_create_group(fsid_kobj, &foxfs_feature_attr_group);
	if (ret)
		goto failure;

#ifdef CONFIG_FOXFS_DEBUG
	fs_info->debug_kobj = kobject_create_and_add("debug", fsid_kobj);
	if (!fs_info->debug_kobj) {
		ret = -ENOMEM;
		goto failure;
	}

	ret = sysfs_create_files(fs_info->debug_kobj, foxfs_debug_mount_attrs);
	if (ret)
		goto failure;
#endif

	/* Discard directory */
	fs_info->discard_kobj = kobject_create_and_add("discard", fsid_kobj);
	if (!fs_info->discard_kobj) {
		ret = -ENOMEM;
		goto failure;
	}

	ret = sysfs_create_files(fs_info->discard_kobj, discard_attrs);
	if (ret)
		goto failure;

	ret = addrm_unknown_feature_attrs(fs_info, true);
	if (ret)
		goto failure;

	ret = sysfs_create_link(fsid_kobj, &fs_info->sb->s_bdi->dev->kobj, "bdi");
	if (ret)
		goto failure;

	fs_info->space_info_kobj = kobject_create_and_add("allocation",
						  fsid_kobj);
	if (!fs_info->space_info_kobj) {
		ret = -ENOMEM;
		goto failure;
	}

	ret = sysfs_create_files(fs_info->space_info_kobj, allocation_attrs);
	if (ret)
		goto failure;

	return 0;
failure:
	foxfs_sysfs_remove_mounted(fs_info);
	return ret;
}

static ssize_t qgroup_enabled_show(struct kobject *qgroups_kobj,
				   struct kobj_attribute *a,
				   char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(qgroups_kobj->parent);
	bool enabled;

	enabled = test_bit(FOXFS_QGROUP_STATUS_BIT_ON, &fs_info->qgroup_flags);

	return sysfs_emit(buf, "%d\n", enabled);
}
FOXFS_ATTR(qgroups, enabled, qgroup_enabled_show);

static ssize_t qgroup_mode_show(struct kobject *qgroups_kobj,
				struct kobj_attribute *a,
				char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(qgroups_kobj->parent);
	ssize_t ret = 0;

	spin_lock(&fs_info->qgroup_lock);
	ASSERT(foxfs_qgroup_enabled(fs_info));
	switch (foxfs_qgroup_mode(fs_info)) {
	case FOXFS_QGROUP_MODE_FULL:
		ret = sysfs_emit(buf, "qgroup\n");
		break;
	case FOXFS_QGROUP_MODE_SIMPLE:
		ret = sysfs_emit(buf, "squota\n");
		break;
	default:
		foxfs_warn(fs_info, "unexpected qgroup mode %d\n",
			   foxfs_qgroup_mode(fs_info));
		break;
	}
	spin_unlock(&fs_info->qgroup_lock);

	return ret;
}
FOXFS_ATTR(qgroups, mode, qgroup_mode_show);

static ssize_t qgroup_inconsistent_show(struct kobject *qgroups_kobj,
					struct kobj_attribute *a,
					char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(qgroups_kobj->parent);
	bool inconsistent;

	inconsistent = test_bit(FOXFS_QGROUP_STATUS_BIT_INCONSISTENT, &fs_info->qgroup_flags);

	return sysfs_emit(buf, "%d\n", inconsistent);
}
FOXFS_ATTR(qgroups, inconsistent, qgroup_inconsistent_show);

static ssize_t qgroup_drop_subtree_thres_show(struct kobject *qgroups_kobj,
					      struct kobj_attribute *a,
					      char *buf)
{
	struct foxfs_fs_info *fs_info = to_fs_info(qgroups_kobj->parent);
	u8 result;

	spin_lock(&fs_info->qgroup_lock);
	result = fs_info->qgroup_drop_subtree_thres;
	spin_unlock(&fs_info->qgroup_lock);

	return sysfs_emit(buf, "%d\n", result);
}

static ssize_t qgroup_drop_subtree_thres_store(struct kobject *qgroups_kobj,
					       struct kobj_attribute *a,
					       const char *buf, size_t len)
{
	struct foxfs_fs_info *fs_info = to_fs_info(qgroups_kobj->parent);
	u8 new_thres;
	int ret;

	ret = kstrtou8(buf, 10, &new_thres);
	if (ret)
		return -EINVAL;

	if (new_thres > FOXFS_MAX_LEVEL)
		return -EINVAL;

	spin_lock(&fs_info->qgroup_lock);
	fs_info->qgroup_drop_subtree_thres = new_thres;
	spin_unlock(&fs_info->qgroup_lock);

	return len;
}
FOXFS_ATTR_RW(qgroups, drop_subtree_threshold, qgroup_drop_subtree_thres_show,
	      qgroup_drop_subtree_thres_store);

/*
 * Qgroups global info
 *
 * Path: /sys/fs/foxfs/<uuid>/qgroups/
 */
static struct attribute *qgroups_attrs[] = {
	FOXFS_ATTR_PTR(qgroups, enabled),
	FOXFS_ATTR_PTR(qgroups, inconsistent),
	FOXFS_ATTR_PTR(qgroups, drop_subtree_threshold),
	FOXFS_ATTR_PTR(qgroups, mode),
	NULL
};
ATTRIBUTE_GROUPS(qgroups);

static void qgroups_release(struct kobject *kobj)
{
	kfree(kobj);
}

static const struct kobj_type qgroups_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = qgroups_groups,
	.release = qgroups_release,
};

static inline struct foxfs_fs_info *qgroup_kobj_to_fs_info(struct kobject *kobj)
{
	return to_fs_info(kobj->parent->parent);
}

#define QGROUP_ATTR(_member, _show_name)					\
static ssize_t foxfs_qgroup_show_##_member(struct kobject *qgroup_kobj,		\
					   struct kobj_attribute *a,		\
					   char *buf)				\
{										\
	struct foxfs_fs_info *fs_info = qgroup_kobj_to_fs_info(qgroup_kobj);	\
	struct foxfs_qgroup *qgroup = container_of(qgroup_kobj,			\
			struct foxfs_qgroup, kobj);				\
	return foxfs_show_u64(&qgroup->_member, &fs_info->qgroup_lock, buf);	\
}										\
FOXFS_ATTR(qgroup, _show_name, foxfs_qgroup_show_##_member)

#define QGROUP_RSV_ATTR(_name, _type)						\
static ssize_t foxfs_qgroup_rsv_show_##_name(struct kobject *qgroup_kobj,	\
					     struct kobj_attribute *a,		\
					     char *buf)				\
{										\
	struct foxfs_fs_info *fs_info = qgroup_kobj_to_fs_info(qgroup_kobj);	\
	struct foxfs_qgroup *qgroup = container_of(qgroup_kobj,			\
			struct foxfs_qgroup, kobj);				\
	return foxfs_show_u64(&qgroup->rsv.values[_type],			\
			&fs_info->qgroup_lock, buf);				\
}										\
FOXFS_ATTR(qgroup, rsv_##_name, foxfs_qgroup_rsv_show_##_name)

QGROUP_ATTR(rfer, referenced);
QGROUP_ATTR(excl, exclusive);
QGROUP_ATTR(max_rfer, max_referenced);
QGROUP_ATTR(max_excl, max_exclusive);
QGROUP_ATTR(lim_flags, limit_flags);
QGROUP_RSV_ATTR(data, FOXFS_QGROUP_RSV_DATA);
QGROUP_RSV_ATTR(meta_pertrans, FOXFS_QGROUP_RSV_META_PERTRANS);
QGROUP_RSV_ATTR(meta_prealloc, FOXFS_QGROUP_RSV_META_PREALLOC);

/*
 * Qgroup information.
 *
 * Path: /sys/fs/foxfs/<uuid>/qgroups/<level>_<qgroupid>/
 */
static struct attribute *qgroup_attrs[] = {
	FOXFS_ATTR_PTR(qgroup, referenced),
	FOXFS_ATTR_PTR(qgroup, exclusive),
	FOXFS_ATTR_PTR(qgroup, max_referenced),
	FOXFS_ATTR_PTR(qgroup, max_exclusive),
	FOXFS_ATTR_PTR(qgroup, limit_flags),
	FOXFS_ATTR_PTR(qgroup, rsv_data),
	FOXFS_ATTR_PTR(qgroup, rsv_meta_pertrans),
	FOXFS_ATTR_PTR(qgroup, rsv_meta_prealloc),
	NULL
};
ATTRIBUTE_GROUPS(qgroup);

static void qgroup_release(struct kobject *kobj)
{
	struct foxfs_qgroup *qgroup = container_of(kobj, struct foxfs_qgroup, kobj);

	memset(&qgroup->kobj, 0, sizeof(*kobj));
}

static const struct kobj_type qgroup_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.release = qgroup_release,
	.default_groups = qgroup_groups,
};

int foxfs_sysfs_add_one_qgroup(struct foxfs_fs_info *fs_info,
				struct foxfs_qgroup *qgroup)
{
	struct kobject *qgroups_kobj = fs_info->qgroups_kobj;
	int ret;

	if (foxfs_is_testing(fs_info))
		return 0;
	if (qgroup->kobj.state_initialized)
		return 0;
	if (!qgroups_kobj)
		return -EINVAL;

	ret = kobject_init_and_add(&qgroup->kobj, &qgroup_ktype, qgroups_kobj,
			"%hu_%llu", foxfs_qgroup_level(qgroup->qgroupid),
			foxfs_qgroup_subvolid(qgroup->qgroupid));
	if (ret < 0)
		kobject_put(&qgroup->kobj);

	return ret;
}

void foxfs_sysfs_del_qgroups(struct foxfs_fs_info *fs_info)
{
	struct foxfs_qgroup *qgroup;
	struct foxfs_qgroup *next;

	if (foxfs_is_testing(fs_info))
		return;

	rbtree_postorder_for_each_entry_safe(qgroup, next,
					     &fs_info->qgroup_tree, node)
		foxfs_sysfs_del_one_qgroup(fs_info, qgroup);
	if (fs_info->qgroups_kobj) {
		kobject_del(fs_info->qgroups_kobj);
		kobject_put(fs_info->qgroups_kobj);
		fs_info->qgroups_kobj = NULL;
	}
}

/* Called when qgroups get initialized, thus there is no need for locking */
int foxfs_sysfs_add_qgroups(struct foxfs_fs_info *fs_info)
{
	struct kobject *fsid_kobj = &fs_info->fs_devices->fsid_kobj;
	struct foxfs_qgroup *qgroup;
	struct foxfs_qgroup *next;
	int ret = 0;

	if (foxfs_is_testing(fs_info))
		return 0;

	ASSERT(fsid_kobj);
	if (fs_info->qgroups_kobj)
		return 0;

	fs_info->qgroups_kobj = kzalloc_obj(struct kobject);
	if (!fs_info->qgroups_kobj)
		return -ENOMEM;

	ret = kobject_init_and_add(fs_info->qgroups_kobj, &qgroups_ktype,
				   fsid_kobj, "qgroups");
	if (ret < 0)
		goto out;

	rbtree_postorder_for_each_entry_safe(qgroup, next,
					     &fs_info->qgroup_tree, node) {
		ret = foxfs_sysfs_add_one_qgroup(fs_info, qgroup);
		if (ret < 0)
			goto out;
	}

out:
	if (ret < 0)
		foxfs_sysfs_del_qgroups(fs_info);
	return ret;
}

void foxfs_sysfs_del_one_qgroup(struct foxfs_fs_info *fs_info,
				struct foxfs_qgroup *qgroup)
{
	if (foxfs_is_testing(fs_info))
		return;

	if (qgroup->kobj.state_initialized) {
		kobject_del(&qgroup->kobj);
		kobject_put(&qgroup->kobj);
	}
}

/*
 * Change per-fs features in /sys/fs/foxfs/UUID/features to match current
 * values in superblock. Call after any changes to incompat/compat_ro flags
 */
void foxfs_sysfs_feature_update(struct foxfs_fs_info *fs_info)
{
	struct kobject *fsid_kobj;
	int ret;

	if (!fs_info)
		return;

	fsid_kobj = &fs_info->fs_devices->fsid_kobj;
	if (!fsid_kobj->state_initialized)
		return;

	ret = sysfs_update_group(fsid_kobj, &foxfs_feature_attr_group);
	if (ret < 0)
		foxfs_warn(fs_info,
			   "failed to update /sys/fs/foxfs/%pU/features: %d",
			   fs_info->fs_devices->fsid, ret);
}

int __init foxfs_init_sysfs(void)
{
	int ret;

	foxfs_kset = kset_create_and_add("foxfs", NULL, fs_kobj);
	if (!foxfs_kset)
		return -ENOMEM;

	init_feature_attrs();
	ret = sysfs_create_group(&foxfs_kset->kobj, &foxfs_feature_attr_group);
	if (ret)
		goto out2;
	ret = sysfs_merge_group(&foxfs_kset->kobj,
				&foxfs_static_feature_attr_group);
	if (ret)
		goto out_remove_group;

#ifdef CONFIG_FOXFS_DEBUG
	ret = sysfs_create_group(&foxfs_kset->kobj, &foxfs_debug_feature_attr_group);
	if (ret) {
		sysfs_unmerge_group(&foxfs_kset->kobj,
				    &foxfs_static_feature_attr_group);
		goto out_remove_group;
	}
#endif

	return 0;

out_remove_group:
	sysfs_remove_group(&foxfs_kset->kobj, &foxfs_feature_attr_group);
out2:
	kset_unregister(foxfs_kset);

	return ret;
}

void __cold foxfs_exit_sysfs(void)
{
	sysfs_unmerge_group(&foxfs_kset->kobj,
			    &foxfs_static_feature_attr_group);
	sysfs_remove_group(&foxfs_kset->kobj, &foxfs_feature_attr_group);
#ifdef CONFIG_FOXFS_DEBUG
	sysfs_remove_group(&foxfs_kset->kobj, &foxfs_debug_feature_attr_group);
#endif
	kset_unregister(foxfs_kset);
}
