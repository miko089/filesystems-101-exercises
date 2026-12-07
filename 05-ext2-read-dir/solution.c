#include <unistd.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

#include <solution.h>
#include <fs_ext2.h>
#include <fs_malloc.h>
#include <fs_read_le.h>


int dump_dir(int img, int inode_nr)
{
        int err = 0;
        int blockno;
        struct fs_ext2_fs *fs = NULL;
        struct fs_ext2_blkiter *iter = NULL;

        if (fs_ext2_fs_init(&fs, img)) goto fs_clear;
        if (fs_ext2_blkiter_init(&iter, fs, inode_nr)) goto iter_clear;

        uint32_t block_size = fs_ext2_block_size(fs);

        void *buf = fs_xzalloc(block_size);

        while ((err = fs_ext2_blkiter_next(iter, &blockno))) {
                printf("%d\n", blockno); 
                if ((err = fs_ext2_read_block(fs, blockno, buf))) {
                        goto loop_clear;
                }
                void *buf_copy = buf;
                int size = block_size;
                // 9 because direntry can't be smaller
                while (size > 9) {
                        // inode == 0 -> end, because they are 0-indexed and dirs aren't sparse
                        uint32_t inode = read4le(buf_copy);
                        if (!inode) { size = 0; continue; }
                        uint16_t direntry_size = read2le(buf_copy+4);
                        if (size < direntry_size) return -EPROTO;

                        char type = *(char*)(buf_copy+7);
                        int name_size = (int)(*(char*)(buf_copy+6));
                        char *name = fs_xmalloc(name_size+1);
                        memcpy(name, buf_copy+8, name_size+1);
                        name[name_size] = '\0';
                        report_file(inode, (type == 1) ? 'f' : 'd', name);
                        fs_xfree(name);

                        buf_copy += direntry_size;
                        size -= direntry_size;
                }
                memset(buf, 0, block_size);
        }

loop_clear:
        fs_xfree(buf);
iter_clear:
        fs_ext2_blkiter_free(iter);
fs_clear:
        fs_ext2_fs_free(fs);
        return err;
}
