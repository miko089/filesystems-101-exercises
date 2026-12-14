#include <solution.h>
#include <fs_ext2.h>
#include <fs_malloc.h>

#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#include <fs_read_le.h>

#define EXT2_ROOT_INO 2

struct dir_lookup {
	const char *name;
	size_t len;
	int ino;
	int found;
};

struct readdir_ctx {
	struct fs_ext2_fs *fs;
	void *buf;
	fuse_fill_dir_t filler;
	enum fuse_fill_dir_flags fill_flags;
};

static int iter_dir(struct fs_ext2_fs *fs, int dir_ino,
		    int (*cb)(uint32_t ino, const char *name, uint8_t name_len, void *arg),
		    void *arg)
{
	struct fs_ext2_blkiter *iter = NULL;
	int r = fs_ext2_blkiter_init(&iter, fs, dir_ino);
	if (r < 0)
		return r;

	uint32_t bsz = fs_ext2_block_size(fs);
	uint8_t *blk = fs_xmalloc(bsz);
	int blkno;

	while ((r = fs_ext2_blkiter_next(iter, &blkno)) > 0) {
		r = fs_ext2_read_block(fs, blkno, blk);
		if (r < 0)
			break;

		uint32_t pos = 0;
		while (pos + 8 <= bsz) {
			uint32_t entry_ino = read4le(blk + pos);
			uint16_t rec_len = read2le(blk + pos + 4);
			uint8_t name_len = blk[pos + 6];

			if (rec_len < 8 || pos + rec_len > bsz || (rec_len & 3) != 0) {
				r = -EPROTO;
				break;
			}

			if (entry_ino != 0) {
				if (8U + name_len > rec_len) {
					r = -EPROTO;
					break;
				}
				r = cb(entry_ino, (const char *)(blk + pos + 8), name_len, arg);
				if (r != 0)
					break;
			}

			pos += rec_len;
		}
		if (r != 0)
			break;
	}

	fs_xfree(blk);
	fs_ext2_blkiter_free(iter);
	return r < 0 ? r : 0;
}

static int lookup_cb(uint32_t ino, const char *name, uint8_t name_len, void *arg)
{
	struct dir_lookup *ctx = arg;
	if (name_len == ctx->len && memcmp(name, ctx->name, ctx->len) == 0) {
		ctx->ino = (int)ino;
		ctx->found = 1;
		return 1;
	}
	return 0;
}

static int walk_path(struct fs_ext2_fs *fs, const char *path,
		     int *out_ino, struct fs_ext2_inode *out_inode)
{
	if (!path || path[0] != '/')
		return -EINVAL;

	int ino = EXT2_ROOT_INO;
	struct fs_ext2_inode inode;
	int r = fs_ext2_read_inode(fs, ino, &inode);
	if (r < 0)
		return r;

	const char *p = path;
	for (;;) {
		while (*p == '/')
			p++;
		if (*p == '\0')
			break;
		if (!S_ISDIR(inode.mode))
			return -ENOTDIR;

		const char *slash = strchr(p, '/');
		size_t len = slash ? (size_t)(slash - p) : strlen(p);
		if (len > 255)
			return -ENAMETOOLONG;

		struct dir_lookup ctx = {
			.name = p,
			.len = len,
			.ino = 0,
			.found = 0,
		};
		r = iter_dir(fs, ino, lookup_cb, &ctx);
		if (r < 0)
			return r;
		if (!ctx.found)
			return -ENOENT;

		ino = ctx.ino;
		r = fs_ext2_read_inode(fs, ino, &inode);
		if (r < 0)
			return r;

		p += len;
	}

	if (out_ino)
		*out_ino = ino;
	if (out_inode)
		*out_inode = inode;
	return 0;
}

static int read_inode_range(struct fs_ext2_fs *fs, int ino,
			    char *buf, size_t size, off_t offset)
{
	if (offset < 0)
		return -EINVAL;

	struct fs_ext2_blkiter *iter = NULL;
	int r = fs_ext2_blkiter_init(&iter, fs, ino);
	if (r < 0)
		return r;

	uint64_t fsize = fs_ext2_blkiter_size(iter);
	if ((uint64_t)offset >= fsize || size == 0) {
		fs_ext2_blkiter_free(iter);
		return 0;
	}

	size_t to_read = size;
	if ((uint64_t)to_read > fsize - (uint64_t)offset)
		to_read = (size_t)(fsize - (uint64_t)offset);

	uint32_t bsz = fs_ext2_block_size(fs);
	uint8_t *blk = fs_xmalloc(bsz);
	uint64_t target_blk = (uint64_t)offset / bsz;
	size_t blk_off = (size_t)((uint64_t)offset % bsz);
	uint64_t cur_blk = 0;
	size_t copied = 0;
	int blkno;

	while (copied < to_read && (r = fs_ext2_blkiter_next(iter, &blkno)) > 0) {
		if (cur_blk++ < target_blk)
			continue;

		r = fs_ext2_read_block(fs, blkno, blk);
		if (r < 0)
			break;

		size_t chunk = bsz - blk_off;
		if (chunk > to_read - copied)
			chunk = to_read - copied;

		memcpy(buf + copied, blk + blk_off, chunk);
		copied += chunk;
		blk_off = 0;
	}

	fs_xfree(blk);
	fs_ext2_blkiter_free(iter);
	return r < 0 ? r : (int)copied;
}

static void fill_stat(struct stat *stbuf, const struct fs_ext2_fs *fs,
		      int ino, const struct fs_ext2_inode *inode)
{
	memset(stbuf, 0, sizeof(*stbuf));
	stbuf->st_ino = (ino_t)ino;
	stbuf->st_mode = inode->mode;
	stbuf->st_nlink = inode->links_count;
	stbuf->st_uid = inode->uid;
	stbuf->st_gid = inode->gid;
	stbuf->st_size = (off_t)inode->size;
	stbuf->st_blksize = (blksize_t)fs_ext2_block_size(fs);
	stbuf->st_blocks = (blkcnt_t)inode->blocks;
	stbuf->st_atime = (time_t)inode->atime;
	stbuf->st_mtime = (time_t)inode->mtime;
	stbuf->st_ctime = (time_t)inode->ctime;
}

static int ext2_getattr(const char *path, struct stat *stbuf,
			struct fuse_file_info *fi)
{
	(void)fi;
	struct fs_ext2_fs *fs = fuse_get_context()->private_data;
	int ino;
	struct fs_ext2_inode inode;
	int r = walk_path(fs, path, &ino, &inode);
	if (r < 0)
		return r;

	fill_stat(stbuf, fs, ino, &inode);
	return 0;
}

static int ext2_readlink(const char *path, char *buf, size_t size)
{
	struct fs_ext2_fs *fs = fuse_get_context()->private_data;
	int ino;
	struct fs_ext2_inode inode;
	int r = walk_path(fs, path, &ino, &inode);
	if (r < 0)
		return r;
	if (!S_ISLNK(inode.mode))
		return -EINVAL;
	if (size == 0)
		return 0;

	size_t max_copy = size - 1;
	if (inode.blocks == 0) {
		if (inode.size > sizeof(inode.inline_data))
			return -EPROTO;
		size_t n = inode.size < max_copy ? (size_t)inode.size : max_copy;
		memcpy(buf, inode.inline_data, n);
		buf[n] = '\0';
		return 0;
	}

	int n = read_inode_range(fs, ino, buf, max_copy, 0);
	if (n < 0)
		return n;
	buf[n] = '\0';
	return 0;
}

static int readdir_cb(uint32_t ino, const char *name, uint8_t name_len, void *arg)
{
	struct readdir_ctx *ctx = arg;
	struct fs_ext2_inode inode;
	int r = fs_ext2_read_inode(ctx->fs, (int)ino, &inode);
	if (r < 0)
		return r;

	struct stat st;
	fill_stat(&st, ctx->fs, (int)ino, &inode);

	char name_z[256];
	memcpy(name_z, name, name_len);
	name_z[name_len] = '\0';
	return ctx->filler(ctx->buf, name_z, &st, 0, ctx->fill_flags) ? 1 : 0;
}

static int ext2_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
			off_t offset, struct fuse_file_info *fi,
			enum fuse_readdir_flags flags)
{
	(void)offset;
	(void)fi;

	struct fs_ext2_fs *fs = fuse_get_context()->private_data;
	int ino;
	struct fs_ext2_inode inode;
	int r = walk_path(fs, path, &ino, &inode);
	if (r < 0)
		return r;
	if (!S_ISDIR(inode.mode))
		return -ENOTDIR;

	struct readdir_ctx ctx = {
		.fs = fs,
		.buf = buf,
		.filler = filler,
		.fill_flags = (flags & FUSE_READDIR_PLUS) ? FUSE_FILL_DIR_PLUS : 0,
	};
	return iter_dir(fs, ino, readdir_cb, &ctx);
}

static int ext2_open(const char *path, struct fuse_file_info *fi)
{
	if ((fi->flags & O_ACCMODE) != O_RDONLY || (fi->flags & (O_TRUNC | O_APPEND)))
		return -EROFS;

	struct fs_ext2_fs *fs = fuse_get_context()->private_data;
	int ino;
	struct fs_ext2_inode inode;
	int r = walk_path(fs, path, &ino, &inode);
	if (r < 0)
		return r;
	if (S_ISDIR(inode.mode))
		return -EISDIR;

	fi->fh = (uint64_t)ino;
	return 0;
}

static int ext2_read(const char *path, char *buf, size_t size, off_t offset,
		     struct fuse_file_info *fi)
{
	struct fs_ext2_fs *fs = fuse_get_context()->private_data;
	int ino;
	if (fi && fi->fh != 0) {
		ino = (int)fi->fh;
	} else {
		int r = walk_path(fs, path, &ino, NULL);
		if (r < 0)
			return r;
	}
	return read_inode_range(fs, ino, buf, size, offset);
}

static int ext2_erofs(void)
{
	return -EROFS;
}

static const struct fuse_operations ext2_ops = {
	.getattr = ext2_getattr,
	.readlink = ext2_readlink,
	.readdir = ext2_readdir,
	.open = ext2_open,
	.read = ext2_read,
	.mknod = (void *)ext2_erofs,
	.mkdir = (void *)ext2_erofs,
	.unlink = (void *)ext2_erofs,
	.rmdir = (void *)ext2_erofs,
	.symlink = (void *)ext2_erofs,
	.rename = (void *)ext2_erofs,
	.link = (void *)ext2_erofs,
	.chmod = (void *)ext2_erofs,
	.chown = (void *)ext2_erofs,
	.truncate = (void *)ext2_erofs,
	.write = (void *)ext2_erofs,
	.setxattr = (void *)ext2_erofs,
	.removexattr = (void *)ext2_erofs,
	.create = (void *)ext2_erofs,
	.utimens = (void *)ext2_erofs,
};

int ext2fuse(int img, const char *mntp)
{
	struct fs_ext2_fs *fs = NULL;
	int r = fs_ext2_fs_init(&fs, img);
	if (r < 0)
		return r;

	char *argv[] = {"exercise", "-f", (char *)mntp, NULL};
	r = fuse_main(3, argv, &ext2_ops, fs);
	fs_ext2_fs_free(fs);
	return r;
}
