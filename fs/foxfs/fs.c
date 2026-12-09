// SPDX-License-Identifier: GPL-2.0

#include <linux/crc32.h>
#include "messages.h"
#include "fs.h"
#include "accessors.h"
#include "volumes.h"

static const struct foxfs_csums {
	u16		size;
	const char	name[10];
} foxfs_csums[] = {
	[FOXFS_CSUM_TYPE_CRC32] = { .size = 4, .name = "crc32c" },
	[FOXFS_CSUM_TYPE_XXHASH] = { .size = 8, .name = "xxhash64" },
	[FOXFS_CSUM_TYPE_SHA256] = { .size = 32, .name = "sha256" },
	[FOXFS_CSUM_TYPE_BLAKE2] = { .size = 32, .name = "blake2b" },
};

/* This exists for foxfs-progs usages. */
u16 foxfs_csum_type_size(u16 type)
{
	return foxfs_csums[type].size;
}

int foxfs_super_csum_size(const struct foxfs_super_block *s)
{
	u16 t = foxfs_super_csum_type(s);

	/* csum type is validated at mount time. */
	return foxfs_csum_type_size(t);
}

const char *foxfs_super_csum_name(u16 csum_type)
{
	/* csum type is validated at mount time. */
	return foxfs_csums[csum_type].name;
}

size_t __attribute_const__ foxfs_get_num_csums(void)
{
	return ARRAY_SIZE(foxfs_csums);
}

void foxfs_csum(u16 csum_type, const u8 *data, size_t len, u8 *out)
{
	switch (csum_type) {
	case FOXFS_CSUM_TYPE_CRC32:
		put_unaligned_le32(~crc32c(~0, data, len), out);
		break;
	case FOXFS_CSUM_TYPE_XXHASH:
		put_unaligned_le64(xxh64(data, len, 0), out);
		break;
	case FOXFS_CSUM_TYPE_SHA256:
		sha256(data, len, out);
		break;
	case FOXFS_CSUM_TYPE_BLAKE2:
		blake2b(NULL, 0, data, len, out, 32);
		break;
	default:
		/* Checksum type is validated at mount time. */
		BUG();
	}
}

void foxfs_csum_init(struct foxfs_csum_ctx *ctx, u16 csum_type)
{
	ctx->csum_type = csum_type;
	switch (ctx->csum_type) {
	case FOXFS_CSUM_TYPE_CRC32:
		ctx->crc32 = ~0;
		break;
	case FOXFS_CSUM_TYPE_XXHASH:
		xxh64_reset(&ctx->xxh64, 0);
		break;
	case FOXFS_CSUM_TYPE_SHA256:
		sha256_init(&ctx->sha256);
		break;
	case FOXFS_CSUM_TYPE_BLAKE2:
		blake2b_init(&ctx->blake2b, 32);
		break;
	default:
		/* Checksum type is validated at mount time. */
		BUG();
	}
}

void foxfs_csum_update(struct foxfs_csum_ctx *ctx, const u8 *data, size_t len)
{
	switch (ctx->csum_type) {
	case FOXFS_CSUM_TYPE_CRC32:
		ctx->crc32 = crc32c(ctx->crc32, data, len);
		break;
	case FOXFS_CSUM_TYPE_XXHASH:
		xxh64_update(&ctx->xxh64, data, len);
		break;
	case FOXFS_CSUM_TYPE_SHA256:
		sha256_update(&ctx->sha256, data, len);
		break;
	case FOXFS_CSUM_TYPE_BLAKE2:
		blake2b_update(&ctx->blake2b, data, len);
		break;
	default:
		/* Checksum type is validated at mount time. */
		BUG();
	}
}

void foxfs_csum_final(struct foxfs_csum_ctx *ctx, u8 *out)
{
	switch (ctx->csum_type) {
	case FOXFS_CSUM_TYPE_CRC32:
		put_unaligned_le32(~ctx->crc32, out);
		break;
	case FOXFS_CSUM_TYPE_XXHASH:
		put_unaligned_le64(xxh64_digest(&ctx->xxh64), out);
		break;
	case FOXFS_CSUM_TYPE_SHA256:
		sha256_final(&ctx->sha256, out);
		break;
	case FOXFS_CSUM_TYPE_BLAKE2:
		blake2b_final(&ctx->blake2b, out);
		break;
	default:
		/* Checksum type is validated at mount time. */
		BUG();
	}
}

/*
 * For regular builds, any block size <= page size is supported.
 * For experimental builds, any block size between FOXFS_MIN_BLOCKSIZE
 * and FOXFS_MAX_BLOCKSIZE (inclusive) is supported.
 */
bool __attribute_const__ foxfs_supported_blocksize(u32 blocksize)
{
	/* @blocksize should be validated first. */
	ASSERT(is_power_of_2(blocksize) && blocksize >= FOXFS_MIN_BLOCKSIZE &&
	       blocksize <= FOXFS_MAX_BLOCKSIZE);

	if (blocksize <= PAGE_SIZE)
		return true;
#ifdef CONFIG_FOXFS_EXPERIMENTAL
	/*
	 * For bs > ps support it's done by specifying a minimal folio order
	 * for filemap, thus implying large data folios.
	 * For HIGHMEM systems, we can not always access the content of a (large)
	 * folio in one go, but go through them page by page.
	 *
	 * A lot of features don't implement a proper PAGE sized loop for large
	 * folios, this includes:
	 *
	 * - compression
	 * - verity
	 * - encoded write
	 *
	 * Considering HIGHMEM is such a pain to deal with and it's going
	 * to be deprecated eventually, just reject HIGHMEM && bs > ps cases.
	 *
	 * Finally, for bs > ps cases, we need to set the minimal folio order,
	 * which requires transparent hugepage.
	 */
	if (blocksize > PAGE_SIZE) {
		if (IS_ENABLED(CONFIG_HIGHMEM))
			return false;

		if (!IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE))
			return false;
	}
	return true;
#endif
	return false;
}

/*
 * Start exclusive operation @type, return true on success.
 */
bool foxfs_exclop_start(struct foxfs_fs_info *fs_info,
			enum foxfs_exclusive_operation type)
{
	bool ret = false;

	spin_lock(&fs_info->super_lock);
	if (fs_info->exclusive_operation == FOXFS_EXCLOP_NONE) {
		fs_info->exclusive_operation = type;
		ret = true;
	}
	spin_unlock(&fs_info->super_lock);

	return ret;
}

/*
 * Conditionally allow to enter the exclusive operation in case it's compatible
 * with the running one.  This must be paired with foxfs_exclop_start_unlock()
 * and foxfs_exclop_finish().
 *
 * Compatibility:
 * - the same type is already running
 * - when trying to add a device and balance has been paused
 * - not FOXFS_EXCLOP_NONE - this is intentionally incompatible and the caller
 *   must check the condition first that would allow none -> @type
 */
bool foxfs_exclop_start_try_lock(struct foxfs_fs_info *fs_info,
				 enum foxfs_exclusive_operation type)
{
	spin_lock(&fs_info->super_lock);
	if (fs_info->exclusive_operation == type ||
	    (fs_info->exclusive_operation == FOXFS_EXCLOP_BALANCE_PAUSED &&
	     type == FOXFS_EXCLOP_DEV_ADD))
		return true;

	spin_unlock(&fs_info->super_lock);
	return false;
}

void foxfs_exclop_start_unlock(struct foxfs_fs_info *fs_info)
{
	spin_unlock(&fs_info->super_lock);
}

void foxfs_exclop_finish(struct foxfs_fs_info *fs_info)
{
	spin_lock(&fs_info->super_lock);
	WRITE_ONCE(fs_info->exclusive_operation, FOXFS_EXCLOP_NONE);
	spin_unlock(&fs_info->super_lock);
	sysfs_notify(&fs_info->fs_devices->fsid_kobj, NULL, "exclusive_operation");
}

void foxfs_exclop_balance(struct foxfs_fs_info *fs_info,
			  enum foxfs_exclusive_operation op)
{
	switch (op) {
	case FOXFS_EXCLOP_BALANCE_PAUSED:
		spin_lock(&fs_info->super_lock);
		ASSERT(fs_info->exclusive_operation == FOXFS_EXCLOP_BALANCE ||
		       fs_info->exclusive_operation == FOXFS_EXCLOP_DEV_ADD ||
		       fs_info->exclusive_operation == FOXFS_EXCLOP_NONE ||
		       fs_info->exclusive_operation == FOXFS_EXCLOP_BALANCE_PAUSED);
		fs_info->exclusive_operation = FOXFS_EXCLOP_BALANCE_PAUSED;
		spin_unlock(&fs_info->super_lock);
		break;
	case FOXFS_EXCLOP_BALANCE:
		spin_lock(&fs_info->super_lock);
		ASSERT(fs_info->exclusive_operation == FOXFS_EXCLOP_BALANCE_PAUSED);
		fs_info->exclusive_operation = FOXFS_EXCLOP_BALANCE;
		spin_unlock(&fs_info->super_lock);
		break;
	default:
		foxfs_warn(fs_info,
			"invalid exclop balance operation %d requested", op);
	}
}

void __foxfs_set_fs_incompat(struct foxfs_fs_info *fs_info, u64 flag,
			     const char *name)
{
	struct foxfs_super_block *disk_super;
	u64 features;

	disk_super = fs_info->super_copy;
	features = foxfs_super_incompat_flags(disk_super);
	if (!(features & flag)) {
		spin_lock(&fs_info->super_lock);
		features = foxfs_super_incompat_flags(disk_super);
		if (!(features & flag)) {
			features |= flag;
			foxfs_set_super_incompat_flags(disk_super, features);
			foxfs_info(fs_info,
				"setting incompat feature flag for %s (0x%llx)",
				name, flag);
		}
		spin_unlock(&fs_info->super_lock);
		set_bit(FOXFS_FS_FEATURE_CHANGED, &fs_info->flags);
	}
}

void __foxfs_clear_fs_incompat(struct foxfs_fs_info *fs_info, u64 flag,
			       const char *name)
{
	struct foxfs_super_block *disk_super;
	u64 features;

	disk_super = fs_info->super_copy;
	features = foxfs_super_incompat_flags(disk_super);
	if (features & flag) {
		spin_lock(&fs_info->super_lock);
		features = foxfs_super_incompat_flags(disk_super);
		if (features & flag) {
			features &= ~flag;
			foxfs_set_super_incompat_flags(disk_super, features);
			foxfs_info(fs_info,
				"clearing incompat feature flag for %s (0x%llx)",
				name, flag);
		}
		spin_unlock(&fs_info->super_lock);
		set_bit(FOXFS_FS_FEATURE_CHANGED, &fs_info->flags);
	}
}

void __foxfs_set_fs_compat_ro(struct foxfs_fs_info *fs_info, u64 flag,
			      const char *name)
{
	struct foxfs_super_block *disk_super;
	u64 features;

	disk_super = fs_info->super_copy;
	features = foxfs_super_compat_ro_flags(disk_super);
	if (!(features & flag)) {
		spin_lock(&fs_info->super_lock);
		features = foxfs_super_compat_ro_flags(disk_super);
		if (!(features & flag)) {
			features |= flag;
			foxfs_set_super_compat_ro_flags(disk_super, features);
			foxfs_info(fs_info,
				"setting compat-ro feature flag for %s (0x%llx)",
				name, flag);
		}
		spin_unlock(&fs_info->super_lock);
		set_bit(FOXFS_FS_FEATURE_CHANGED, &fs_info->flags);
	}
}

void __foxfs_clear_fs_compat_ro(struct foxfs_fs_info *fs_info, u64 flag,
				const char *name)
{
	struct foxfs_super_block *disk_super;
	u64 features;

	disk_super = fs_info->super_copy;
	features = foxfs_super_compat_ro_flags(disk_super);
	if (features & flag) {
		spin_lock(&fs_info->super_lock);
		features = foxfs_super_compat_ro_flags(disk_super);
		if (features & flag) {
			features &= ~flag;
			foxfs_set_super_compat_ro_flags(disk_super, features);
			foxfs_info(fs_info,
				"clearing compat-ro feature flag for %s (0x%llx)",
				name, flag);
		}
		spin_unlock(&fs_info->super_lock);
		set_bit(FOXFS_FS_FEATURE_CHANGED, &fs_info->flags);
	}
}
