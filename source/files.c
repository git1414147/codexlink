#define _GNU_SOURCE
#include "site.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#define READ_FLAGS (O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
#define DAV_METHODS "GET, HEAD, OPTIONS, PROPFIND, PUT, MKCOL, DELETE, MOVE, COPY"

static int walk(const char *path, const char *prefix, char name[NAME_MAX + 1]) {
    size_t prefix_length = strlen(prefix);
    if (strncmp(path, prefix, prefix_length) || (path[prefix_length] && path[prefix_length] != '/')) {
        errno = EPERM;
        return -1;
    }
    char root[PATH_MAX];
    if (!state_path(root, sizeof(root), "files")) return -1;
    int fd = open(root, DIR_FLAGS);
    if (fd < 0) return -1;
    strcpy(name, ".");
    for (const char *p = path + prefix_length; *p;) {
        while (*p == '/') p++;
        if (!*p) break;
        size_t length = strcspn(p, "/");
        if (length > NAME_MAX || (length == 1 && p[0] == '.') ||
            (length == 2 && p[0] == '.' && p[1] == '.') || memchr(p, '\\', length)) {
            close(fd);
            errno = EPERM;
            return -1;
        }
        memcpy(name, p, length);
        name[length] = 0;
        p += length;
        while (*p == '/') p++;
        if (!*p) break;
        int next = openat(fd, name, DIR_FLAGS);
        close(fd);
        if (next < 0) return -1;
        fd = next;
    }
    return fd;
}

static int error_file(struct mg_connection *conn) {
    if (errno == ENOENT || errno == ENOTDIR) return failure(conn, 404, "文件或目录不存在");
    if (errno == EEXIST || errno == ENOTEMPTY) return failure(conn, 409, "目标已经存在");
    if (errno == EACCES || errno == EPERM || errno == ELOOP) return failure(conn, 403, "无法访问共享文件");
    return failure(conn, 500, "共享文件操作失败");
}

static int regular_stat(int fd, const char *name, struct stat *stat) {
    if (fstatat(fd, name, stat, AT_SYMLINK_NOFOLLOW) < 0) return -1;
    if (S_ISDIR(stat->st_mode) || S_ISREG(stat->st_mode)) return 0;
    errno = EPERM;
    return -1;
}

static char *encode(const char *text, int path) {
    char *output = malloc(strlen(text) * 3 + 1), *w = output;
    if (!output) return NULL;
    const char *safe = path ? "/-_.~" : "-_.~";
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if ((*p < 128 && isalnum(*p)) || strchr(safe, *p)) *w++ = (char)*p;
        else { snprintf(w, 4, "%%%02X", *p); w += 3; }
    }
    *w = 0;
    return output;
}

static void html_escape(FILE *out, const char *value) {
    for (const char *p = value; *p; p++) {
        switch (*p) {
        case '&': fputs("&amp;", out); break;
        case '<': fputs("&lt;", out); break;
        case '>': fputs("&gt;", out); break;
        case '"': fputs("&quot;", out); break;
        default: fputc(*p, out); break;
        }
    }
}

static void dav_entry(FILE *out, const char *path, const struct stat *info) {
    char *href = encode(path, 1);
    if (!href) return;
    time_t updated = info->st_mtime;
    struct tm utc;
    char timestamp[64];
    gmtime_r(&updated, &utc);
    strftime(timestamp, sizeof(timestamp), "%a, %d %b %Y %H:%M:%S GMT", &utc);
    fprintf(out, "<d:response><d:href>%s</d:href><d:propstat><d:prop><d:resourcetype>%s</d:resourcetype>",
        href, S_ISDIR(info->st_mode) ? "<d:collection/>" : "");
    free(href);
    if (S_ISREG(info->st_mode)) fprintf(out, "<d:getcontentlength>%lld</d:getcontentlength>", (long long)info->st_size);
    fprintf(out, "<d:getlastmodified>%s</d:getlastmodified></d:prop><d:status>HTTP/1.1 200 OK</d:status>"
                 "</d:propstat></d:response>", timestamp);
}

static int listing(struct mg_connection *conn, int fd, const char *name, const char *path,
                   const struct stat *info, int browser) {
    const char *depth = mg_get_header(conn, "Depth");
    if (!browser && (!depth || (strcmp(depth, "0") && strcmp(depth, "1"))))
        return failure(conn, 403, "请将 WebDAV Depth 设置为 0 或 1");
    char *body = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&body, &size);
    if (!out) return error_file(conn);
    char directory[PATH_MAX];
    snprintf(directory, sizeof(directory), "%s%s", path,
             S_ISDIR(info->st_mode) && path[strlen(path)-1] != '/' ? "/" : "");
    if (browser) {
        fputs("<!doctype html><meta charset=utf-8><title>CodexLink WebDAV</title><h1>共享文件</h1><ul>", out);
        if (strcmp(name, ".")) fputs("<li><a href=\"../\">上一级</a></li>", out);
    } else {
        fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?><d:multistatus xmlns:d=\"DAV:\">", out);
        dav_entry(out, directory, info);
    }
    if (S_ISDIR(info->st_mode) && (browser || !strcmp(depth, "1"))) {
        int child_fd = openat(fd, name, DIR_FLAGS);
        DIR *dir = child_fd >= 0 ? fdopendir(child_fd) : NULL;
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir))) {
                if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
                    !strncmp(entry->d_name, ".codexlink-upload-", 18)) continue;
                struct stat child;
                if (regular_stat(child_fd, entry->d_name, &child) < 0) continue;
                int isdir = S_ISDIR(child.st_mode);
                if (browser) {
                    char *href = encode(entry->d_name, 0);
                    if (!href) continue;
                    fprintf(out, "<li><a href=\"%s%s\">", href, isdir ? "/" : "");
                    html_escape(out, entry->d_name);
                    fputs(isdir ? "/</a></li>" : "</a></li>", out);
                    free(href);
                } else {
                    char child_path[PATH_MAX];
                    int n = snprintf(child_path, sizeof(child_path), "%s%s%s", directory, entry->d_name, isdir ? "/" : "");
                    if (n >= 0 && (size_t)n < sizeof(child_path)) dav_entry(out, child_path, &child);
                }
            }
            closedir(dir);
        } else if (child_fd >= 0) close(child_fd);
    }
    fputs(browser ? "</ul>" : "</d:multistatus>", out);
    fclose(out);
    int result = reply(conn, browser ? 200 : 207, browser ? "text/html; charset=utf-8" : "application/xml",
                       "", body, size);
    free(body);
    return result;
}

static int retrieve(struct mg_connection *conn, int parent, const char *name) {
    int fd = openat(parent, name, READ_FLAGS);
    if (fd < 0) return error_file(conn);
    struct stat info;
    if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        return failure(conn, 403, "无法访问共享文件");
    }
    char headers[NAME_MAX * 3 + 200], range_header[120] = "";
    char *quoted = encode(name, 0);
    const char *range = mg_get_header(conn, "Range");
    long long first = 0, last = (long long)info.st_size - 1;
    int status = 200;
    if (range) {
        char c;
        long long a, b;
        if (sscanf(range, "bytes=%lld-%lld%c", &a, &b, &c) == 2 && a >= 0 && b >= a) {
            first = a;
            if (b < last) last = b;
        } else if (sscanf(range, "bytes=-%lld%c", &a, &c) == 1 && a > 0) {
            first = a < (long long)info.st_size ? (long long)info.st_size - a : 0;
        } else if (sscanf(range, "bytes=%lld%c", &a, &c) == 2 && a >= 0 && c == '-') {
            first = a;
        } else {
            first = last + 1;
        }
        if (first > last) {
            snprintf(range_header, sizeof(range_header), "Content-Range: bytes */%lld\r\n", (long long)info.st_size);
            close(fd);
            free(quoted);
            return reply(conn, 416, "application/octet-stream", range_header, NULL, 0);
        }
        status = 206;
        snprintf(range_header, sizeof(range_header), "Content-Range: bytes %lld-%lld/%lld\r\n",
                first, last, (long long)info.st_size);
    }
    snprintf(headers, sizeof(headers), "Content-Disposition: attachment; filename*=UTF-8''%s\r\n"
             "Accept-Ranges: bytes\r\n%s", quoted ? quoted : "", range_header);
    int result = file_reply(conn, status, "application/octet-stream", headers, fd, first, last - first + 1);
    free(quoted);
    close(fd);
    return result;
}

static int temporary(int fd, char temp[48]) {
    for (int tries = 0; tries < 4; tries++) {
        unsigned char id[8];
        if (!random_data(id, sizeof(id))) return -1;
        strcpy(temp, ".codexlink-upload-");
        for (size_t i = 0; i < sizeof(id); i++) snprintf(temp + 18 + 2*i, 3, "%02x", id[i]);
        int result = openat(fd, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (result >= 0 || errno != EEXIST) return result;
    }
    return -1;
}

static int transfer_file(struct mg_connection *conn, int fd, int input, int *received) {
    const struct mg_request_info *req = input < 0 ? mg_get_request_info(conn) : NULL;
    char buffer[FILE_BUFFER];
    int total = 0, outcome = 0;
    for (;;) {
        int n = input < 0 ? mg_read(conn, buffer, sizeof(buffer)) : (int)read(input, buffer, sizeof(buffer));
        if (!n) break;
        if (n < 0) { outcome = 400; break; }
        total += n;
        if (total > MAX_UPLOAD) { outcome = 413; break; }
        int wrote = 0;
        while (wrote < n) {
            ssize_t count = write(fd, buffer + wrote, (size_t)(n - wrote));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { outcome = 500; break; }
            wrote += (int)count;
        }
        if (outcome) break;
    }
    if (received) *received = total;
    if (input < 0 && req->content_length >= 0 && total != req->content_length && !outcome) outcome = 400;
    return outcome;
}

static int replace(struct mg_connection *conn, int parent, const char *name, int input) {
    const struct mg_request_info *req = mg_get_request_info(conn);
    if (input < 0 && req->content_length > MAX_UPLOAD) return failure(conn, 413, "单个文件最大 64 MiB");
    struct stat info;
    int existing = regular_stat(parent, name, &info) == 0;
    if (!existing && errno != ENOENT) return error_file(conn);
    if (existing && S_ISDIR(info.st_mode)) return failure(conn, 409, "目标是一个目录");
    const char *fresh = mg_get_header(conn, input < 0 ? "If-None-Match" : "Overwrite");
    int exclusive = fresh && !strcmp(fresh, input < 0 ? "*" : "F");
    if (existing && exclusive)
        return failure(conn, 412, "目标文件已存在");
    char temp[48];
    int fd = temporary(parent, temp);
    if (fd < 0) return error_file(conn);
    int outcome = transfer_file(conn, fd, input, NULL);
    if (close(fd) < 0 && !outcome) outcome = 500;
    if (!outcome && renameat2(parent, temp, parent, name, exclusive ? RENAME_NOREPLACE : 0) < 0)
        outcome = exclusive && errno == EEXIST ? 412 : 500;
    if (outcome) {
        unlinkat(parent, temp, 0);
        return failure(conn, outcome, outcome == 412 ? "目标文件已存在" : outcome == 413 ? "单个文件最大 64 MiB" : "文件传输未完成");
    }
    return reply(conn, existing ? 204 : 201, "application/json", "", NULL, 0);
}

static int remove_tree(int parent, const char *name, int nesting) {
    if (nesting > 64) { errno = EPERM; return -1; }
    int fd = openat(parent, name, DIR_FLAGS);
    if (fd < 0 && (errno == ENOTDIR || errno == ELOOP)) return unlinkat(parent, name, 0);
    if (fd < 0) return -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return -1; }
    int error = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (remove_tree(fd, entry->d_name, nesting + 1) < 0) { error = errno; break; }
    }
    closedir(dir);
    if (error) { errno = error; return -1; }
    return unlinkat(parent, name, AT_REMOVEDIR);
}

static int move_copy(struct mg_connection *conn, const char *prefix, int parent, const char *name, int move) {
    const char *destination = mg_get_header(conn, "Destination");
    const char *host = mg_get_header(conn, "Host");
    char decoded[PATH_MAX], target[NAME_MAX + 1];
    if (!destination) return failure(conn, 400, "缺少目标路径");
    if (!strncmp(destination, "https://", 8)) {
        const char *start = destination + 8;
        const char *slash = strchr(start, '/');
        if (!slash || !host || (size_t)(slash-start) != strlen(host) || strncasecmp(start, host, strlen(host)))
            return failure(conn, 403, "目标地址不受信任");
        destination = slash;
    }
    if (mg_url_decode(destination, (int)strlen(destination), decoded, sizeof(decoded), 0) < 0 ||
        strchr(decoded, '?') || strchr(decoded, '#'))
        return failure(conn, 400, "目标路径无效");
    int fd = walk(decoded, prefix, target);
    if (fd < 0) return error_file(conn);
    int result;
    struct stat entry;
    int exists = regular_stat(fd, target, &entry) == 0;
    const char *overwrite = mg_get_header(conn, "Overwrite");
    if (!strcmp(target, ".") || (!exists && errno != ENOENT)) {
        result = failure(conn, 403, "目标路径不允许修改");
    } else if (exists && overwrite && !strcmp(overwrite, "F")) {
        result = failure(conn, 412, "目标文件已存在");
    } else if (move) {
        int exclusive = overwrite && !strcmp(overwrite,"F");
        if (renameat2(parent,name,fd,target,exclusive ? RENAME_NOREPLACE : 0)==0)
            result = reply(conn, exists ? 204 : 201, "application/json", "", NULL, 0);
        else if (exclusive && errno==EEXIST) result = failure(conn,412,"目标文件已存在");
        else result = error_file(conn);
    } else {
        int in = openat(parent, name, READ_FLAGS);
        if (in < 0) result = error_file(conn);
        else {
            struct stat info;
            result = fstat(in, &info) == 0 && S_ISREG(info.st_mode) ?
                replace(conn, fd, target, in) : failure(conn, 405, "目录请使用移动功能");
            close(in);
        }
    }
    close(fd);
    return result;
}

int files_handle(struct mg_connection *conn, const char *prefix) {
    const struct mg_request_info *req = mg_get_request_info(conn);
    const char *method = req->request_method, *path = req->local_uri;
    if (!strcmp(method, "OPTIONS"))
        return reply(conn, 200, "application/json", "DAV: 1\r\nAllow: " DAV_METHODS "\r\nMS-Author-Via: DAV\r\n", NULL, 0);
    char name[NAME_MAX + 1];
    int parent = walk(path, prefix, name);
    if (parent < 0) return error_file(conn);
    int root = !strcmp(name, "."), get = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    int result;
    struct stat info;
    if (!root && !strcmp(method, "PUT")) result = replace(conn, parent, name, -1);
    else if (!root && !strcmp(method, "MKCOL"))
        result = mkdirat(parent, name, 0700) == 0 ?
            reply(conn, 201, "application/json", "", NULL, 0) : error_file(conn);
    else if (regular_stat(parent, name, &info) < 0) result = error_file(conn);
    else if (!strcmp(method, "PROPFIND")) result = listing(conn, parent, name, path, &info, 0);
    else if (get && S_ISREG(info.st_mode)) result = retrieve(conn, parent, name);
    else if (get && !strcmp(prefix, "/webdav")) result = listing(conn, parent, name, path, &info, 1);
    else if (!root && !strcmp(method, "DELETE"))
        result = remove_tree(parent, name, 0) == 0 ?
            reply(conn, 204, "application/json", "", NULL, 0) : error_file(conn);
    else if (!root && (!strcmp(method, "MOVE") || !strcmp(method, "COPY")))
        result = move_copy(conn, prefix, parent, name, !strcmp(method, "MOVE"));
    else result = failure(conn, 405, "共享文件操作不支持");
    close(parent);
    return result;
}

const char *codex_image_type(const char *name, int fd) {
    unsigned char bytes[12];
    ssize_t n = pread(fd,bytes,sizeof(bytes),0);
    const char *ext = strrchr(name,'.');
    if (!ext || n < 0) return NULL;
    if (!strcasecmp(ext,".png") && n >= 8 && !memcmp(bytes,"\x89PNG\r\n\x1a\n",8)) return "image/png";
    if ((!strcasecmp(ext,".jpg") || !strcasecmp(ext,".jpeg")) && n >= 3 &&
        bytes[0] == 0xff && bytes[1] == 0xd8 && bytes[2] == 0xff) return "image/jpeg";
    if (!strcasecmp(ext,".gif") && n >= 6 &&
        (!memcmp(bytes,"GIF87a",6) || !memcmp(bytes,"GIF89a",6))) return "image/gif";
    if (!strcasecmp(ext,".webp") && n == 12 && !memcmp(bytes,"RIFF",4) &&
        !memcmp(bytes+8,"WEBP",4)) return "image/webp";
    return NULL;
}

int codex_image_handle(struct mg_connection *conn, const char *name) {
    size_t length = strlen(name);
    if (!length || length > NAME_MAX || *name == '.' || strpbrk(name,"/\\\r\n"))
        return failure(conn,404,"图片不存在");
    char test_root[PATH_MAX];
    const char *directory = CODEX_IMAGE_DIRECTORY;
    if (fixture_mode) {
        if (!state_path(test_root,sizeof(test_root),"codex-images")) return failure(conn,404,"图片不存在");
        directory = test_root;
    }
    int parent = open(directory,DIR_FLAGS);
    if (parent < 0) return failure(conn,404,"图片不存在");
    int fd = openat(parent,name,READ_FLAGS);
    close(parent);
    if (fd < 0) return failure(conn,404,"图片不存在");
    struct stat info;
    const char *type = fstat(fd,&info) == 0 && S_ISREG(info.st_mode) && info.st_size <= MAX_UPLOAD ?
        codex_image_type(name,fd) : NULL;
    int result = type ? file_reply(conn,200,type,
        "Content-Disposition: inline\r\nCross-Origin-Resource-Policy: same-origin\r\n",fd,0,info.st_size) :
        failure(conn,404,"图片不存在或格式不受支持");
    close(fd);
    return result;
}

static int valid_attachment_name(const char *name) {
    size_t length = strlen(name);
    if (!length || length > NAME_MAX || !strcmp(name,".") || !strcmp(name,"..")) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 32 || *p == 127 || *p == '/' || *p == '\\') return 0;
    return 1;
}

int qq_publish_shared_files(const char *outbox, int *saved) {
    int parent = open(outbox, DIR_FLAGS);
    if (parent < 0) return 0;
    int source = openat(parent, ".share", DIR_FLAGS);
    int missing = source < 0 && errno == ENOENT;
    close(parent);
    if (source < 0) return missing;

    DIR *entries = fdopendir(source);
    if (!entries) { close(source); return 0; }
    char path[PATH_MAX];
    int root = state_path(path, sizeof(path), "files") ? open(path, DIR_FLAGS) : -1;
    int target = -1;
    if (root >= 0) {
        if (mkdirat(root, "QQ分享", 0700) == 0 || errno == EEXIST)
            target = openat(root, "QQ分享", DIR_FLAGS);
        close(root);
    }
    struct stat directory;
    if (target < 0 || fstat(source, &directory) < 0) {
        if (target >= 0) close(target);
        closedir(entries);
        return 0;
    }

    int ok = 1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(entries);
        if (!entry) {
            if (errno) ok = 0;
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        int input = valid_attachment_name(name) ? openat(source, name, READ_FLAGS) : -1;
        struct stat file;
        if (input < 0 || fstat(input, &file) < 0 || !S_ISREG(file.st_mode) ||
            file.st_uid != directory.st_uid || file.st_nlink != 1 || file.st_size > MAX_UPLOAD) {
            if (input >= 0) close(input);
            ok = 0;
            continue;
        }

        char temp[48];
        int output = temporary(target, temp);
        if (output >= 0) {
            int error = transfer_file(NULL, output, input, NULL);
            if (close(output) < 0) error = 500;
            if (!error && renameat2(target, temp, target, name, RENAME_NOREPLACE) == 0)
                (*saved)++;
            else {
                unlinkat(target, temp, 0);
                ok = 0;
            }
        } else ok = 0;
        close(input);
    }
    close(target);
    closedir(entries);
    return ok;
}

static int attachment_root(char path[PATH_MAX]) {
    if (fixture_mode) {
        if (!state_path(path,PATH_MAX,"codex-attachments")) return -1;
    } else strcpy(path,CODEX_ATTACHMENT_DIRECTORY);
    return open(path,DIR_FLAGS);
}

static int open_attachment(const char *key, char root_path[PATH_MAX], struct stat *info) {
    if (strspn(key,"0123456789abcdef") != 32 || key[32] != '/' || !valid_attachment_name(key+33)) return -1;
    char id[33];
    memcpy(id,key,32);
    id[32] = 0;
    int root = attachment_root(root_path);
    if (root < 0) return -1;
    int dir = openat(root,id,DIR_FLAGS);
    close(root);
    if (dir < 0) return -1;
    int fd = openat(dir,key+33,READ_FLAGS);
    close(dir);
    if (fd < 0) return -1;
    if (fstat(fd,info) == 0 && S_ISREG(info->st_mode) && info->st_size <= MAX_UPLOAD) return fd;
    close(fd);
    return -1;
}

int codex_attachment_path(const char *key, char *path, size_t size, int *image) {
    char root_path[PATH_MAX];
    struct stat info;
    int fd = open_attachment(key,root_path,&info);
    if (fd < 0) return 0;
    *image = codex_image_type(key+33,fd) != NULL;
    close(fd);
    int length = snprintf(path,size,"%s/%s",root_path,key);
    return length >= 0 && (size_t)length < size;
}

int store_attachment(const char *name,char *key,size_t capacity,int (*writer)(int,void *),void *context) {
    if (!valid_attachment_name(name) || strlen(name)+34>capacity) return 400;
    char path[PATH_MAX], id[33];
    unsigned char bytes[16];
    struct stat settings;
    int root = attachment_root(path);
    if (root < 0) return 500;
    if (fstat(root,&settings) < 0 || !random_data(bytes,sizeof(bytes))) {
        close(root);
        return 500;
    }
    for (size_t i = 0; i < sizeof(bytes); i++) snprintf(id+i*2,3,"%02x",bytes[i]);
    if (mkdirat(root,id,0700) < 0) {
        close(root);
        return 500;
    }
    int dir = openat(root,id,DIR_FLAGS);
    int result = 500;
    if (dir >= 0) {
        char temp[48];
        int fd = temporary(dir,temp);
        if (fd >= 0) {
            result = writer(fd,context);
            if (!result && (fchown(fd,-1,settings.st_gid) < 0 || fchmod(fd,0640) < 0)) result = 500;
            if (close(fd) < 0 && !result) result = 500;
            if (!result && (fchown(dir,-1,settings.st_gid) < 0 || fchmod(dir,0750) < 0 ||
                renameat(dir,temp,dir,name) < 0)) result = 500;
            if (result) unlinkat(dir,temp,0);
        }
        close(dir);
    }
    if (result) unlinkat(root,id,AT_REMOVEDIR);
    close(root);
    if (!result) snprintf(key,capacity,"%s/%s",id,name);
    return result;
}

struct attachment_upload {
    struct mg_connection *conn;
    int received;
    long long body_ms;
};

static long long upload_millis(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (long long)now.tv_sec*1000+now.tv_nsec/1000000;
}

static int receive_upload(int fd,void *context) {
    struct attachment_upload *upload=context;
    long long start=upload_millis();
    int result=transfer_file(upload->conn,fd,-1,&upload->received);
    upload->body_ms=upload_millis()-start;
    return result==400 ? 408 : result;
}

static int upload_attachment(struct mg_connection *conn, const char *name) {
    long long expected=mg_get_request_info(conn)->content_length;
    if (expected > MAX_UPLOAD)
        return failure(conn,413,"单个文件最大 64 MiB");
    char key[NAME_MAX+34];
    struct attachment_upload upload={.conn=conn};
    long long start=upload_millis();
    int result=store_attachment(name,key,sizeof(key),receive_upload,&upload);
    fprintf(stderr,"Web attachment: status=%d received=%d expected=%lld body_ms=%lld total_ms=%lld\n",
        result ? result : 201,upload.received,expected,upload.body_ms,upload_millis()-start);
    if (result) return failure(conn,result,result==400 ? "附件名称无效" :
        result==408 ? "网站未收到完整附件，请重试" :
        result==413 ? "单个文件最大 64 MiB" : "附件上传未完成");
    json_object *body = json_object_new_object();
    json_object_object_add(body,"id",json_object_new_string(key));
    return response_json(conn,201,body);
}

int codex_attachment_handle(struct mg_connection *conn, const char *key) {
    const char *method = mg_get_request_info(conn)->request_method;
    if (!strcmp(method,"POST")) return upload_attachment(conn,key);
    if (strcmp(method,"GET") && strcmp(method,"HEAD")) return failure(conn,405,"附件操作不支持");
    char path[PATH_MAX];
    struct stat info;
    int fd = open_attachment(key,path,&info);
    if (fd < 0) return failure(conn,404,"附件不存在");
    const char *type = codex_image_type(key+33,fd);
    int result;
    if (type) result = file_reply(conn,200,type,
        "Content-Disposition: inline\r\nCross-Origin-Resource-Policy: same-origin\r\n",fd,0,info.st_size);
    else {
        char *filename = encode(key+33,0);
        char headers[NAME_MAX*3+80];
        snprintf(headers,sizeof(headers),"Content-Disposition: attachment; filename*=UTF-8''%s\r\n",filename ? filename : "");
        free(filename);
        result = file_reply(conn,200,"application/octet-stream",headers,fd,0,info.st_size);
    }
    close(fd);
    return result;
}
