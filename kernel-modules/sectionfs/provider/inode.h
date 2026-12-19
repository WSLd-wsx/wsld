// SPDX-License-Identifier: GPL-2.0
static inline bool wsx_valid_inode(struct file *f)
{
	return IS_DAX(file_inode(f)) && file_inode(f)->i_sb->s_magic == FUSE_SUPER_MAGIC;
}
