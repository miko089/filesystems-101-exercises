#pragma once

#include <stdint.h>

struct fs_ext2_fs;
struct fs_ext2_blkiter;

struct fs_ext2_inode {
	uint16_t mode;
	uint16_t uid;
	uint16_t gid;
	uint16_t links_count;
	uint64_t size;
	uint32_t atime;
	uint32_t ctime;
	uint32_t mtime;
	uint32_t blocks;
	uint8_t inline_data[60];
};

/**
   Allocate and initialise the reader of an ext2 file system. An image
   to read is open at file descriptor @fd. @fs doesn't take the ownership of @fd.

   Return values:
   * 0 if successful,
   * a (negative) errno code if an IO or memory allocation error occurred,
   * -EPROTO if the superblock or blockgroup descriptors are corrupted.
 */
int fs_ext2_fs_init(struct fs_ext2_fs **fs, int fd);

/**
   Free resources associated with an ext2 reader @fs.

   Note: ext2_fs_free(NULL) is a no-op.
 */
void fs_ext2_fs_free(struct fs_ext2_fs *fs);

/**
   Allocate and initialise an iterator over blocks of an inode @ino.
   The inode data may be sparse; unallocated blocks (holes) are reported
   as block number 0. The iterator must return block numbers in the same order
   as they would be fetched by a sequential read.

   Hint: you may compare your iterator with results produced by `blocks`
   command of `debugfs`.

   Return values:
   * 0 if successful,
   * a (negative) errno code if an IO or memory allocation error occurred,
   * -EINVAL if the inode number is out range,
   * -ENOENT if the inode number is valid, but the inode is not in use,
   * -EPROTO if the inode has a corrupted block list (e.g. block numbers
             are out of range).
 */
int fs_ext2_blkiter_init(struct fs_ext2_blkiter **i, struct fs_ext2_fs *fs, int ino);

/**
   Advance the iterator, and return the next block number in @blkno.

   Return values:
   * +1 if successful and @blkno was updated with a new block number,
   * 0 if successful and the iteration is over,
   * a (negative) errno code if an error occurred.
 */
int fs_ext2_blkiter_next(struct fs_ext2_blkiter *i, int *blkno);

/**
   Free resources associated with an iterator @i.

   Note: ext2_blkiter_free(NULL) is a no-op.
 */
void fs_ext2_blkiter_free(struct fs_ext2_blkiter *i);

/**
  Return values:
  * ext2 @fs block size in bytes always
*/
uint32_t fs_ext2_block_size(const struct fs_ext2_fs *fs);

/**
  Read block @blkno into @buf. If @blkno is 0 (a sparse hole), @buf is
  zero-filled.

  Return values:
  * 0 on success
  * -EPROTO if protocol error
  * negative @errno else
*/
int fs_ext2_read_block(const struct fs_ext2_fs *fs, int blkno, void *buf);

/**
  Return values:
  * byte size (i_size) of the inode bound to @i
*/
uint64_t fs_ext2_blkiter_size(const struct fs_ext2_blkiter *i);

int fs_ext2_read_inode(const struct fs_ext2_fs *fs, int ino, struct fs_ext2_inode *inode);
