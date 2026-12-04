#include <solution.h>   // abspath(), report_path(), report_error()

#include <stdio.h>      // snprintf(), NULL
#include <stdbool.h>    // bool, true, false
#include <string.h>     // strlen(), strcmp(), strchr(), strrchr(), memcpy()
#include <errno.h>      // errno, ENOENT, ENOTDIR, ELOOP, ENAMETOOLONG
#include <fcntl.h>      // open(), openat(), O_PATH, O_DIRECTORY, O_NOFOLLOW
#include <unistd.h>     // readlink(), ssize_t
#include <sys/stat.h>   // struct stat, lstat(), S_ISLNK(), S_ISDIR()
#include <limits.h>     // PATH_MAX, NAME_MAX

#define MAX_SYMLINKS 40
#define MAX_DEPTH 2048

struct dir_level {
        char name[NAME_MAX + 1];
        int fd;
};

bool build_parent_path(struct dir_level *stack, int top, char *buf, size_t size)
{
        if (top == 0) {
                if (size < 2) return false;
                buf[0] = '/';
                buf[1] = '\0';
                return true;
        }

        size_t off = 0;
        for (int i = 1; i <= top; i++) {
                size_t nlen = strlen(stack[i].name);
                if (off + 1 + nlen + 1 >= size)
                        return false;
                buf[off++] = '/';
                memcpy(buf + off, stack[i].name, nlen);
                off += nlen;
        }

        if (off + 1 >= size)
                return false;
        buf[off++] = '/';
        buf[off] = '\0';
        return true;
}

void cleanup_stack(struct dir_level *stack, int top)
{
        for (int i = 0; i <= top; i++) {
                if (stack[i].fd >= 0) {
                        close(stack[i].fd);
                        stack[i].fd = -1;
                }
        }
}

void abspath(const char *path)
{
        if (!path || !*path) {
            report_error("/", "", ENOENT);
            return;
        }

        struct dir_level stack[MAX_DEPTH];
        int top = 0;

        int root_fd = open("/", O_PATH | O_DIRECTORY);
        if (root_fd < 0) {
            report_error("/", "", errno);
            return;
        }
        stack[0].fd = root_fd;
        stack[0].name[0] = '\0';

        char left[PATH_MAX * 2];
        size_t plen = strlen(path);
        if (plen >= sizeof(left)) {
                close(root_fd);
                report_error("/", "", ENAMETOOLONG);
                return;
        }
        memcpy(left, path, plen+1);

        char *cur = left;
        int symlink_count = 0;

        while (true) {
                while (*cur == '/')
                        cur++;
                if (!*cur) {
                        char resolved[PATH_MAX];
                        if (!build_parent_path(stack, top, resolved, sizeof(resolved))) {
                                cleanup_stack(stack, top);
                                report_error("/", "", ENAMETOOLONG);
                        } else {
                                cleanup_stack(stack, top);
                                report_path(resolved);
                        }
                        return;
                }

                char *slash = strchr(cur, '/');
                size_t clen = slash ? (size_t)(slash - cur) : strlen(cur);
                if (clen > NAME_MAX) {
                        char parent[PATH_MAX];
                        build_parent_path(stack, top, parent, sizeof(parent));
                        cleanup_stack(stack, top);
                        report_error(parent, "", ENAMETOOLONG);
                        return;
                }

                char comp[NAME_MAX + 1];
                memcpy(comp, cur, clen);
                comp[clen] = '\0';

                bool has_next = false;
                if (slash) {
                        cur = slash;
                        char *p = slash;
                        while (*p == '/')
                                p++;
                        if (*p != '\0')
                                has_next = true;
                } else {
                        cur += clen;
                }

                if (strcmp(comp, ".") == 0) {
                        continue;
                }

                if (strcmp(comp, "..") == 0) {
                        if (top > 0) {
                                close(stack[top].fd);
                                top--;
                        }
                        continue;
                }

                int child_fd = openat(stack[top].fd, comp, O_PATH | O_NOFOLLOW);
                if (child_fd < 0) {
                        char parent[PATH_MAX];
                        build_parent_path(stack, top, parent, sizeof(parent));
                        cleanup_stack(stack, top);
                        report_error(parent, comp, errno);
                        return;
                }

                struct stat st;
                if (fstat(child_fd, &st) < 0) {
                        char parent[PATH_MAX];
                        build_parent_path(stack, top, parent, sizeof(parent));
                        close(child_fd);
                        cleanup_stack(stack, top);
                        report_error(parent, comp, errno);
                        return;
                }

                if (S_ISLNK(st.st_mode)) {
                        close(child_fd);
                        if (++symlink_count > MAX_SYMLINKS) {
                                char parent[PATH_MAX];
                                build_parent_path(stack, top, parent, sizeof(parent));
                                cleanup_stack(stack, top);
                                report_error(parent, comp, ELOOP);
                                return;
                        }

                        char target[PATH_MAX];
                        ssize_t tlen = readlinkat(stack[top].fd, comp, target, sizeof(target) - 1);
                        if (tlen < 0) {
                                char parent[PATH_MAX];
                                build_parent_path(stack, top, parent, sizeof(parent));
                                cleanup_stack(stack, top);
                                report_error(parent, comp, errno);
                                return;
                        }
                        target[tlen] = '\0';

                        if (target[0] == '/') {
                                while (top > 0)
                                        close(stack[top--].fd);
                        }

                        bool need_slash = (*cur && target[tlen - 1] != '/' && *cur != '/');
                        size_t cur_len = strlen(cur);
                        size_t nlen = (size_t)tlen + (need_slash ? 1 : 0) + cur_len;
                        if (nlen >= sizeof(left)) {
                                char parent[PATH_MAX];
                                build_parent_path(stack, top, parent, sizeof(parent));
                                cleanup_stack(stack, top);
                                report_error(parent, comp, ENAMETOOLONG);
                                return;
                        }

                        char new_left[PATH_MAX * 2];
                        memcpy(new_left, target, (size_t)tlen);
                        size_t off = (size_t)tlen;
                        if (need_slash)
                                new_left[off++] = '/';
                        memcpy(new_left + off, cur, cur_len + 1);

                        memcpy(left, new_left, nlen + 1);
                        cur = left;
                        continue;
                }

                if (S_ISDIR(st.st_mode)) {
                        if (top + 1 >= MAX_DEPTH) {
                                char parent[PATH_MAX];
                                build_parent_path(stack, top, parent, sizeof(parent));
                                close(child_fd);
                                cleanup_stack(stack, top);
                                report_error(parent, comp, ENAMETOOLONG);
                                return;
                        }
                        top++;
                        stack[top].fd = child_fd;
                        snprintf(stack[top].name, NAME_MAX+1, "%s", comp);
                        stack[top].name[NAME_MAX] = '\0';
                        continue;
                }

                if (slash != NULL || has_next) {
                        char parent[PATH_MAX];
                        build_parent_path(stack, top, parent, sizeof(parent));
                        close(child_fd);
                        cleanup_stack(stack, top);
                        report_error(parent, comp, ENOTDIR);
                        return;
                }

                char parent[PATH_MAX];
                build_parent_path(stack, top, parent, sizeof(parent));
                size_t parent_len = strlen(parent);
                size_t comp_len = strlen(comp);

                close(child_fd);
                cleanup_stack(stack, top);

                if (parent_len + comp_len >= PATH_MAX) {
                        report_error(parent, comp, ENAMETOOLONG);
                } else {
                        char result[PATH_MAX];
                        memcpy(result, parent, parent_len);
                        memcpy(result + parent_len, comp, comp_len + 1);
                        report_path(result);
                }

                return;
        }
}

