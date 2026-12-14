#include <fs_ext2.h>
#include <fs_malloc.h>

#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

#define EXT2_SUPERBLOCK_OFFSET 1024
#define EXT2_SUPERBLOCK_SIZE   1024
#define EXT2_SUPER_MAGIC       0xEF53
#define EXT2_BGD_SIZE          32
#define EXT2_INODE_BASE_SIZE   128
#define EXT2_N_BLOCKS          15
#define EXT2_NDIR_BLOCKS       12
#define EXT2_S_IFMT            0xF000
#define EXT2_S_IFLNK           0xA000
#define EXT2_MAX_INDIRECTION   3

struct ext2_bgd {
	uint32_t block_bitmap;
	uint32_t inode_bitmap;
	uint32_t inode_table;
};

struct fs_ext2_fs {
	int img_fd;
	uint32_t block_size;
	uint32_t ptrs_per_block;
	uint32_t blocks_per_group;
	uint32_t inodes_per_group;
	uint32_t starting_block;
	uint32_t number_inodes;
	uint32_t number_blocks;
	uint32_t num_groups;
	uint16_t inode_size;
	struct ext2_bgd *groups;
};

struct blk_frame {
	uint8_t *buf;
	uint32_t idx;
	int depth;
};

struct fs_ext2_blkiter {
	const struct fs_ext2_fs *fs;
	uint64_t size;
	uint64_t remaining_blocks;
	uint64_t zero_run;
	uint32_t i_block[EXT2_N_BLOCKS];
	int top_idx;
	int sp;
	struct blk_frame stack[EXT2_MAX_INDIRECTION];
};

static uint32_t read4le(const uint8_t *bytes)
{
	return ((uint32_t)bytes[0]
		| ((uint32_t)bytes[1] << 8)
		| ((uint32_t)bytes[2] << 16)
		| ((uint32_t)bytes[3] << 24));
}

static uint16_t read2le(const uint8_t *bytes)
{
	return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static int pread_exact(int fd, void *buf, size_t len, off_t offset)
{
	uint8_t *p = buf;
	size_t remaining = len;

	while (remaining > 0) {
		ssize_t n = pread(fd, p, remaining, offset);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			return -EPROTO;
		p += n;
		offset += n;
		remaining -= (size_t)n;
	}
	return 0;
}

static bool is_valid_block_or_zero(const struct fs_ext2_fs *fs, uint32_t blk)
{
	return blk == 0 || (blk >= fs->starting_block && blk < fs->number_blocks);
}

static int load_indirect_block(struct fs_ext2_blkiter *it, int level, uint32_t blk, int depth)
{
	const struct fs_ext2_fs *fs = it->fs;
	struct blk_frame *f = &it->stack[level];

	if (!f->buf)
		f->buf = fs_xmalloc(fs->block_size);

	int r = pread_exact(fs->img_fd, f->buf, fs->block_size,
			    (off_t)blk * fs->block_size);
	if (r < 0)
		return r;

	for (uint32_t j = 0; j < fs->ptrs_per_block; j++) {
		uint32_t entry = read4le(f->buf + j * 4);
		if (!is_valid_block_or_zero(fs, entry))
			return -EPROTO;
	}

	f->idx = 0;
	f->depth = depth;
	return 0;
}

int fs_ext2_fs_init(struct fs_ext2_fs **fs, int fd)
{
	uint8_t sb[EXT2_SUPERBLOCK_SIZE];
	int r = pread_exact(fd, sb, sizeof(sb), EXT2_SUPERBLOCK_OFFSET);
	if (r < 0)
		return r;

	uint16_t magic = read2le(sb + 56);
	if (magic != EXT2_SUPER_MAGIC)
		return -EPROTO;

	uint32_t log_block_size = read4le(sb + 24);
	if (log_block_size > 6)
		return -EPROTO;

	uint32_t block_size = 1024U << log_block_size;
	uint32_t starting_block = read4le(sb + 20);
	uint32_t expected_start = (block_size == 1024U) ? 1U : 0U;
	if (starting_block != expected_start)
		return -EPROTO;

	uint32_t number_inodes = read4le(sb + 0);
	uint32_t number_blocks = read4le(sb + 4);
	uint32_t blocks_per_group = read4le(sb + 32);
	uint32_t inodes_per_group = read4le(sb + 40);
	if (number_inodes == 0 || number_blocks <= starting_block ||
	    blocks_per_group == 0 || inodes_per_group == 0)
		return -EPROTO;

	uint32_t rev_level = read4le(sb + 76);
	uint16_t inode_size = (rev_level == 0) ? EXT2_INODE_BASE_SIZE : read2le(sb + 88);
	if (inode_size < EXT2_INODE_BASE_SIZE || inode_size > block_size ||
	    (inode_size & (inode_size - 1)) != 0 || block_size % inode_size != 0)
		return -EPROTO;

	uint64_t usable_blocks = (uint64_t)number_blocks - starting_block;
	uint64_t num_groups64 = (usable_blocks + blocks_per_group - 1) / blocks_per_group;
	if (num_groups64 == 0 || num_groups64 > UINT32_MAX ||
	    num_groups64 * inodes_per_group < number_inodes)
		return -EPROTO;

	uint32_t num_groups = (uint32_t)num_groups64;
	size_t bgdt_bytes = (size_t)num_groups * EXT2_BGD_SIZE;
	uint8_t *raw_bgdt = fs_xmalloc(bgdt_bytes);

	off_t bgdt_offset = (off_t)(starting_block + 1) * block_size;
	r = pread_exact(fd, raw_bgdt, bgdt_bytes, bgdt_offset);
	if (r < 0) {
		fs_xfree(raw_bgdt);
		return r;
	}

	struct ext2_bgd *groups = fs_xmalloc((size_t)num_groups * sizeof(*groups));
	uint64_t itable_blocks = ((uint64_t)inodes_per_group * inode_size + block_size - 1) / block_size;

	for (uint32_t g = 0; g < num_groups; g++) {
		const uint8_t *desc = raw_bgdt + (size_t)g * EXT2_BGD_SIZE;
		uint32_t bmap = read4le(desc + 0);
		uint32_t imap = read4le(desc + 4);
		uint32_t itbl = read4le(desc + 8);

		if (bmap < starting_block || bmap >= number_blocks ||
		    imap < starting_block || imap >= number_blocks ||
		    itbl < starting_block || (uint64_t)itbl + itable_blocks > number_blocks) {
			fs_xfree(groups);
			fs_xfree(raw_bgdt);
			return -EPROTO;
		}

		groups[g].block_bitmap = bmap;
		groups[g].inode_bitmap = imap;
		groups[g].inode_table = itbl;
	}
	fs_xfree(raw_bgdt);

	struct fs_ext2_fs *result = fs_xmalloc(sizeof(*result));
	result->img_fd = fd;
	result->block_size = block_size;
	result->ptrs_per_block = block_size / 4;
	result->blocks_per_group = blocks_per_group;
	result->inodes_per_group = inodes_per_group;
	result->starting_block = starting_block;
	result->number_inodes = number_inodes;
	result->number_blocks = number_blocks;
	result->num_groups = num_groups;
	result->inode_size = inode_size;
	result->groups = groups;

	*fs = result;
	return 0;
}

void fs_ext2_fs_free(struct fs_ext2_fs *fs)
{
	if (!fs)
		return;

	fs_xfree(fs->groups);
	fs_xfree(fs);
}

uint32_t fs_ext2_block_size(const struct fs_ext2_fs *fs)
{
	return fs->block_size;
}

int fs_ext2_read_block(const struct fs_ext2_fs *fs, int blkno, void *buf)
{
	if (blkno == 0) {
		memset(buf, 0, fs->block_size);
		return 0;
	}
	if (blkno < 0)
		return -EPROTO;

	uint32_t blk = (uint32_t)blkno;
	if (blk < fs->starting_block || blk >= fs->number_blocks)
		return -EPROTO;

	return pread_exact(fs->img_fd, buf, fs->block_size,
			   (off_t)blk * fs->block_size);
}

static int read_inode_raw(const struct fs_ext2_fs *fs, int ino, uint8_t inode_buf[EXT2_INODE_BASE_SIZE])
{
	if (ino < 1 || (uint32_t)ino > fs->number_inodes)
		return -EINVAL;

	uint32_t idx = (uint32_t)(ino - 1);
	uint32_t group = idx / fs->inodes_per_group;
	uint32_t local_idx = idx % fs->inodes_per_group;

	uint8_t bitmap_byte;
	off_t bitmap_off = (off_t)fs->groups[group].inode_bitmap * fs->block_size +
			   (off_t)(local_idx / 8);
	int r = pread_exact(fs->img_fd, &bitmap_byte, 1, bitmap_off);
	if (r < 0)
		return r;
	if (((bitmap_byte >> (local_idx % 8)) & 1U) == 0)
		return -ENOENT;

	uint32_t inodes_per_block = fs->block_size / fs->inode_size;
	uint32_t table_blk = fs->groups[group].inode_table + local_idx / inodes_per_block;
	uint32_t offset_in_blk = (local_idx % inodes_per_block) * fs->inode_size;
	off_t inode_off = (off_t)table_blk * fs->block_size + offset_in_blk;

	return pread_exact(fs->img_fd, inode_buf, EXT2_INODE_BASE_SIZE, inode_off);
}

int fs_ext2_read_inode(const struct fs_ext2_fs *fs, int ino, struct fs_ext2_inode *inode)
{
	uint8_t buf[EXT2_INODE_BASE_SIZE];
	int r = read_inode_raw(fs, ino, buf);
	if (r < 0)
		return r;

	inode->mode = read2le(buf + 0);
	inode->uid = read2le(buf + 2);
	inode->size = read4le(buf + 4);
	inode->atime = read4le(buf + 8);
	inode->ctime = read4le(buf + 12);
	inode->mtime = read4le(buf + 16);
	inode->gid = read2le(buf + 24);
	inode->links_count = read2le(buf + 26);
	inode->blocks = read4le(buf + 28);
	memcpy(inode->inline_data, buf + 40, sizeof(inode->inline_data));
	return 0;
}

int fs_ext2_blkiter_init(struct fs_ext2_blkiter **it, struct fs_ext2_fs *fs, int ino)
{
	uint8_t inode_buf[EXT2_INODE_BASE_SIZE];
	int r = read_inode_raw(fs, ino, inode_buf);
	if (r < 0)
		return r;

	struct fs_ext2_blkiter *result = fs_xzalloc(sizeof(*result));
	result->fs = fs;

	uint16_t mode = read2le(inode_buf + 0);
	result->size = read4le(inode_buf + 4);

	uint32_t blocks_512 = read4le(inode_buf + 28);
	if ((mode & EXT2_S_IFMT) == EXT2_S_IFLNK && blocks_512 == 0) {
		*it = result;
		return 0;
	}

	for (int k = 0; k < EXT2_N_BLOCKS; k++) {
		uint32_t blk = read4le(inode_buf + 40 + k * 4);
		if (!is_valid_block_or_zero(fs, blk)) {
			fs_xfree(result);
			return -EPROTO;
		}
		result->i_block[k] = blk;
	}

	result->remaining_blocks = (result->size == 0)
		? 0
		: (result->size - 1) / fs->block_size + 1;

	*it = result;
	return 0;
}

static int emit_zero_run(struct fs_ext2_blkiter *i, int levels, int *blkno)
{
	uint64_t count = 1;
	uint64_t p = i->fs->ptrs_per_block;

	for (int k = 0; k < levels; k++) {
		if (count >= i->remaining_blocks || count > UINT64_MAX / p) {
			count = i->remaining_blocks;
			break;
		}
		count *= p;
	}

	if (count > i->remaining_blocks)
		count = i->remaining_blocks;

	i->zero_run = count - 1;
	i->remaining_blocks--;
	*blkno = 0;
	return 1;
}

int fs_ext2_blkiter_next(struct fs_ext2_blkiter *i, int *blkno)
{
	if (i->remaining_blocks == 0)
		return 0;

	if (i->zero_run > 0) {
		i->zero_run--;
		i->remaining_blocks--;
		*blkno = 0;
		return 1;
	}

	for (;;) {
		if (i->sp > 0) {
			struct blk_frame *f = &i->stack[i->sp - 1];
			if (f->idx >= i->fs->ptrs_per_block) {
				i->sp--;
				continue;
			}

			uint32_t blk = read4le(f->buf + f->idx * 4);
			f->idx++;

			if (f->depth > 0) {
				if (blk == 0)
					return emit_zero_run(i, f->depth, blkno);

				int r = load_indirect_block(i, i->sp, blk, f->depth - 1);
				if (r < 0)
					return r;
				i->sp++;
				continue;
			}

			i->remaining_blocks--;
			*blkno = (int)blk;
			return 1;
		}

		if (i->top_idx >= EXT2_N_BLOCKS)
			return -EPROTO;

		int cur = i->top_idx++;
		uint32_t blk = i->i_block[cur];

		if (cur >= EXT2_NDIR_BLOCKS) {
			int depth = cur - EXT2_NDIR_BLOCKS;
			if (blk == 0)
				return emit_zero_run(i, depth + 1, blkno);

			int r = load_indirect_block(i, 0, blk, depth);
			if (r < 0)
				return r;
			i->sp = 1;
			continue;
		}

		i->remaining_blocks--;
		*blkno = (int)blk;
		return 1;
	}
}

uint64_t fs_ext2_blkiter_size(const struct fs_ext2_blkiter *it)
{
	return it->size;
}

void fs_ext2_blkiter_free(struct fs_ext2_blkiter *i)
{
	if (!i)
		return;

	for (int k = 0; k < EXT2_MAX_INDIRECTION; k++)
		fs_xfree(i->stack[k].buf);
	fs_xfree(i);
}
