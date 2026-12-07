#include <solution.h>
#include <fs_ext2.h>
#include <fs_malloc.h>
#include <stdint.h>
#include <unistd.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))

int dump_file(int img, int inode_nr, int out)
{
        int err = 0;
        int blockno;
        struct fs_ext2_fs *fs = NULL;
        struct fs_ext2_blkiter *iter = NULL;

        if (fs_ext2_fs_init(&fs, img)) goto fs_clear;
        if (fs_ext2_blkiter_init(&iter, fs, inode_nr)) goto iter_clear;

        uint32_t block_size = fs_ext2_block_size(fs);
        uint64_t filesize   = fs_ext2_blkiter_size(iter);

        void *buf = fs_xmalloc(block_size);

        while ((err = fs_ext2_blkiter_next(iter, &blockno))) {
                if (!(err = fs_ext2_read_block(fs, blockno, buf))) {
                        write(out, buf, MIN(block_size, filesize));
                        filesize -= MIN(block_size, filesize);
                } else {
                        goto loop_clear;
                }
        }

loop_clear:
        fs_xfree(buf);
iter_clear:
        fs_ext2_blkiter_free(iter);
fs_clear:
        fs_ext2_fs_free(fs);
	return err;
}
