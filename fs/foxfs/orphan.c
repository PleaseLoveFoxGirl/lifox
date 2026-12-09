// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2008 Red Hat.  All rights reserved.
 */

#include "ctree.h"
#include "orphan.h"

int foxfs_insert_orphan_item(struct foxfs_trans_handle *trans,
			     struct foxfs_root *root, u64 offset)
{
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_key key;

	key.objectid = FOXFS_ORPHAN_OBJECTID;
	key.type = FOXFS_ORPHAN_ITEM_KEY;
	key.offset = offset;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;

	return foxfs_insert_empty_item(trans, root, path, &key, 0);
}

int foxfs_del_orphan_item(struct foxfs_trans_handle *trans,
			  struct foxfs_root *root, u64 offset)
{
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_key key;
	int ret = 0;

	key.objectid = FOXFS_ORPHAN_OBJECTID;
	key.type = FOXFS_ORPHAN_ITEM_KEY;
	key.offset = offset;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;

	ret = foxfs_search_slot(trans, root, &key, path, -1, 1);
	if (ret < 0)
		return ret;
	if (ret)
		return -ENOENT;

	return foxfs_del_item(trans, root, path);
}
