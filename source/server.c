#define _GNU_SOURCE
#include "site.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

const char *state_root = "/var/lib/codexlink";
int fixture_mode;
static const char *public_root;
static volatile sig_atomic_t stopping;

typedef struct evp_md_st evp_md;
static const evp_md *(*sha256)(void);
static unsigned char *(*sha256_bytes)(const unsigned char *, size_t, unsigned char *);
static int (*derive)(const char *, int, const unsigned char *, int, int, const evp_md *, int, unsigned char *);
static int (*decode)(unsigned char *, const unsigned char *, int);
static int (*random_bytes)(unsigned char *, int);
static int (*compare)(const void *, const void *, size_t);

int random_data(unsigned char *result, int length) { return random_bytes(result, length) == 1; }
int constant_equal(const void *a, const void *b, size_t length) { return compare(a, b, length) == 0; }
int hash_bytes(const void *bytes, size_t length, unsigned char digest[32]) {
    return sha256_bytes(bytes, length, digest) != NULL;
}
int password_hash(const char *password, const unsigned char salt[16], unsigned char digest[32]) {
    return derive(password, (int)strlen(password), salt, 16, 240000, sha256(), 32, digest) == 1;
}
int base64_decode(unsigned char *result, const char *text, int max_length) {
    size_t length = strlen(text);
    if (length < 4 || length % 4 || (length / 4) * 3 > (size_t)max_length) return -1;
    int bytes = decode(result, (const unsigned char *)text, (int)length);
    if (bytes < 0) return -1;
    if (text[length - 1] == '=') bytes--;
    if (text[length - 2] == '=') bytes--;
    return bytes;
}

static const char *reason(int status) {
    switch (status) {
    case 200: return "OK"; case 201: return "Created"; case 202: return "Accepted";
    case 204: return "No Content"; case 206: return "Partial Content"; case 207: return "Multi-Status";
    case 307: return "Temporary Redirect"; case 400: return "Bad Request"; case 401: return "Unauthorized";
    case 403: return "Forbidden"; case 404: return "Not Found"; case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict"; case 412: return "Precondition Failed"; case 413: return "Payload Too Large";
    case 416: return "Range Not Satisfiable"; case 429: return "Too Many Requests";
    case 503: return "Service Unavailable"; default: return "Internal Server Error";
    }
}

static int headers(struct mg_connection *conn, int status, const char *type, const char *extra, off_t size) {
    return mg_printf(conn, "HTTP/1.1 %d %s\r\nContent-Length: %lld\r\nContent-Type: %s\r\n"
        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
        "Referrer-Policy: no-referrer\r\nContent-Security-Policy: default-src 'none'; style-src 'self' 'unsafe-inline'; "
        "script-src 'self' 'unsafe-inline'; img-src 'self'; connect-src 'self' wss:; form-action 'none'; frame-ancestors 'none'; "
        "base-uri 'none'\r\n%s\r\n", status, reason(status), (long long)size, type, extra ? extra : "");
}

int reply(struct mg_connection *conn, int status, const char *type, const char *extra,
          const void *body, size_t size) {
    if (headers(conn, status, type, extra, (off_t)size) > 0 && size &&
        strcmp(mg_get_request_info(conn)->request_method, "HEAD") != 0) mg_write(conn, body, size);
    return status;
}

int file_reply(struct mg_connection *conn, int status, const char *type, const char *extra,
               int fd, off_t start, off_t length) {
    if (headers(conn, status, type, extra, length) <= 0 ||
        !strcmp(mg_get_request_info(conn)->request_method, "HEAD")) return status;
    char buffer[FILE_BUFFER];
    while (length > 0) {
        size_t amount = length > (off_t)sizeof(buffer) ? sizeof(buffer) : (size_t)length;
        ssize_t got = pread(fd, buffer, amount, start);
        if (got <= 0 || mg_write(conn, buffer, (size_t)got) != got) break;
        length -= got;
        start += got;
    }
    return status;
}

int response_json(struct mg_connection *conn, int status, json_object *body) {
    const char *text = json_object_to_json_string_ext(body, JSON_C_TO_STRING_PLAIN);
    int result = reply(conn, status, "application/json; charset=utf-8", "", text, strlen(text));
    json_object_put(body);
    return result;
}

int failure(struct mg_connection *conn, int status, const char *message) {
    json_object *body = json_object_new_object();
    json_object_object_add(body, "error", json_object_new_string(message));
    return response_json(conn, status, body);
}

const char *json_text(const json_object *obj, const char *key) {
    json_object *item;
    if (obj && json_object_object_get_ex(obj, key, &item) && json_object_is_type(item, json_type_string))
        return json_object_get_string(item);
    return "";
}

json_object *request_json(struct mg_connection *conn) {
    char buf[16385];
    size_t count = 0;
    while (count < sizeof(buf)) {
        int n = mg_read(conn, buf + count, sizeof(buf) - count);
        if (n < 0) return NULL;
        if (!n) break;
        count += (size_t)n;
    }
    if (count == sizeof(buf)) return NULL;
    buf[count] = 0;
    json_object *obj = json_tokener_parse(buf);
    if (!obj || !json_object_is_type(obj, json_type_object)) {
        if (obj) json_object_put(obj);
        return NULL;
    }
    return obj;
}

static const char *remote_ip(struct mg_connection *conn) {
    const char *ip = mg_get_request_info(conn)->remote_addr;
    return strncmp(ip, "::ffff:", 7) == 0 ? ip + 7 : ip;
}

int local_origin(struct mg_connection *conn, int require_origin) {
    const char *origin = mg_get_header(conn, "Origin");
    const char *host = mg_get_header(conn, "Host");
    const char *site = mg_get_header(conn, "Sec-Fetch-Site");
    if (site && !strcmp(site, "cross-site")) return 0;
    if (!origin) return !require_origin;
    return host && !strncasecmp(origin, "https://", 8) && !strcasecmp(origin + 8, host);
}

int state_path(char *out, size_t size, const char *name) {
    int n = snprintf(out, size, "%s/%s", state_root, name);
    return n >= 0 && (size_t)n < size;
}

static int write_all(int fd, const void *bytes, size_t length) {
    const char *cursor = bytes;
    while (length) {
        ssize_t n = write(fd, cursor, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        cursor += n;
        length -= (size_t)n;
    }
    return 0;
}

int write_atomic(const char *path, const char *bytes, size_t length) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp)) { errno = ENAMETOOLONG; return -1; }
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return -1;
    int written = write_all(fd, bytes, length);
    int closed = close(fd);
    if (written == 0 && closed == 0 && rename(tmp, path) == 0) return 0;
    int saved = errno;
    unlink(tmp);
    errno = saved;
    return -1;
}

static long long monotime_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int run(const char *const args[], const char *input, char *output, size_t size, int timeout) {
    int to_child[2] = {-1, -1}, from_child[2] = {-1, -1};
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    pid_t pid = -1;
    if (null < 0 || (input && pipe2(to_child, O_CLOEXEC) < 0) || pipe2(from_child, O_CLOEXEC) < 0) goto bad;
    pid = fork();
    if (pid < 0) goto bad;
    if (!pid) {
        if (dup2(input ? to_child[0] : null, STDIN_FILENO) < 0 ||
            dup2(from_child[1], STDOUT_FILENO) < 0 || dup2(null, STDERR_FILENO) < 0) _exit(126);
        execv(args[0], (char *const *)args);
        _exit(127);
    }
    close(null);
    close(from_child[1]);
    long long deadline = monotime_ms() + (long long)timeout * 1000;
    struct pollfd io[2] = {{from_child[0], POLLIN, 0}, {to_child[1], POLLOUT, 0}};
    size_t remaining = input ? strlen(input) : 0, copied = 0;
    int status = 0, failed = 0;
    if (input) {
        close(to_child[0]);
        if (fcntl(io[1].fd, F_SETFL, O_NONBLOCK) < 0) failed = 1;
    }
    while (!failed) {
        if (!remaining && io[1].fd >= 0) { close(io[1].fd); io[1].fd = -1; }
        if (io[0].fd < 0 && io[1].fd < 0) break;
        long long left = deadline - monotime_ms();
        if (left <= 0) { failed = 1; break; }
        int ready = poll(io, 2, left > INT_MAX ? INT_MAX : (int)left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) { failed = 1; break; }
        if (io[0].revents) {
            char buffer[4096];
            ssize_t n = read(io[0].fd, buffer, sizeof(buffer));
            if (n == 0) { close(io[0].fd); io[0].fd = -1; }
            else if (n < 0) failed = errno != EINTR;
            else if (output && size && copied < size - 1) {
                size_t take = (size_t)n < size - 1 - copied ? (size_t)n : size - 1 - copied;
                memcpy(output + copied, buffer, take);
                copied += take;
            }
        }
        if (io[1].revents) {
            ssize_t n = write(io[1].fd, input, remaining);
            if (n > 0) { input += n; remaining -= (size_t)n; }
            else if (n == 0 || (errno != EINTR && errno != EAGAIN)) failed = 1;
        }
    }
    for (int i = 0; i < 2; i++) if (io[i].fd >= 0) close(io[i].fd);
    if (output && size) {
        while (copied && (output[copied-1] == '\r' || output[copied-1] == '\n')) copied--;
        output[copied] = 0;
    }
    while (!failed) {
        pid_t ended = waitpid(pid, &status, WNOHANG);
        if (ended == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (ended < 0 && errno != EINTR) return -1;
        if (monotime_ms() >= deadline) break;
        struct timespec pause = {.tv_nsec = 10000000};
        nanosleep(&pause, NULL);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return -1;
bad:
    if (null >= 0) close(null);
    for (size_t i = 0; i < 2; i++) {
        if (to_child[i] >= 0) close(to_child[i]);
        if (from_child[i] >= 0) close(from_child[i]);
    }
    return -1;
}

static int asset_status(struct mg_connection *conn, const char *name, const char *type, int code) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", public_root, name) >= (int)sizeof(path))
        return failure(conn, 404, "页面不存在");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (fd < 0) return failure(conn, 404, "页面不存在");
    const char *extra="";
    const char *encoding=mg_get_header(conn,"Accept-Encoding");
    if (encoding && strstr(encoding,"gzip") && !strstr(encoding,"gzip;q=0") && !fstat(fd,&info)) {
        char gz[PATH_MAX];struct stat packed;
        if(snprintf(gz,sizeof(gz),"%s.gz",path)<(int)sizeof(gz)) {
            int z=open(gz,O_RDONLY|O_CLOEXEC);
            if(z>=0 && !fstat(z,&packed) && S_ISREG(packed.st_mode) &&
               packed.st_mtim.tv_sec==info.st_mtim.tv_sec && packed.st_mtim.tv_nsec==info.st_mtim.tv_nsec) {
                close(fd);fd=z;extra="Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n";
            } else if(z>=0)close(z);
        }
    }
    int status = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) ?
        file_reply(conn, code, type, extra, fd, 0, info.st_size) : failure(conn, 404, "页面不存在");
    close(fd);
    return status;
}

static int asset(struct mg_connection *conn, const char *name, const char *type) {
    return asset_status(conn, name, type, 200);
}

#include "onboard.inc"

static int dispatch(struct mg_connection *conn) {
    const struct mg_request_info *req = mg_get_request_info(conn);
    const char *path = req->local_uri, *method = req->request_method;
    const char *peer = remote_ip(conn);
    int read = !strcmp(method, "GET") || !strcmp(method, "HEAD");
    int network = codexlink_local_interface(conn);
    if (!network) return failure(conn, 403, "请通过 Wi-Fi 或 USB 局域网访问");
    int navigation = device_navigation(conn, network);
    if (navigation) return navigation;
    if (!req->is_ssl) return device_handle(conn);
    if (read && !strcmp(path, "/assets/theme.css")) return asset(conn, "theme.css", "text/css; charset=utf-8");
    int dav = !strcmp(path, "/webdav") || !strncmp(path, "/webdav/", 8);
    if (dav) {
        char flag[PATH_MAX];
        if (!state_path(flag, sizeof(flag), "webdav-enabled") || access(flag, F_OK) != 0 || !auth_configured())
            return failure(conn, 404, "WebDAV 未开启");
    }
    const char *requested = mg_get_header(conn, "X-OpenStick-Request");
    int file_api = !strcmp(path, "/api/files") || !strncmp(path, "/api/files/", 11);
    if ((!read || dav || file_api) && !local_origin(conn, 0)) return failure(conn, 403, "请求来源不受信任");
    if (!dav && !read && (!requested || strcmp(requested, "1")))
        return failure(conn, 403, "请求来源不受信任");
    if (!auth_configured()) {
        if (!fixture_mode && !((network == 1 && (!strncmp(peer, "127.", 4) || !strcmp(peer, "::1"))) ||
                              (network == 2 && !strncmp(peer, "192.168.73.", 11))))
            return failure(conn, 403, "请连接设备热点完成首次设置");
        if (read && !strcmp(path, "/")) return asset(conn, "setup.html", "text/html; charset=utf-8");
        if (!read && !strcmp(method, "POST") && !strcmp(path, "/api/setup")) return auth_setup(conn);
        return failure(conn, 401, "请先创建账号");
    }
    if (!strcmp(path, "/api/setup")) return failure(conn, 409, "设备已完成首次设置");
    if (!strcmp(method, "POST") && !strcmp(path, "/api/login")) return auth_login(conn);
    if (read && !strcmp(path, "/login")) return asset(conn, "login.html", "text/html; charset=utf-8");
    if (read && !strcmp(path, "/")) {
        enum access_role role = auth_role(conn, 0);
        return role ? asset(conn, "index.html", "text/html; charset=utf-8") :
            asset_status(conn, "login.html", "text/html; charset=utf-8", 401);
    }
    enum access_role role = auth_role(conn, 1);
    if (!role) return 401;
    if (read && !strcmp(path, "/api/session")) {
        json_object *session = json_object_new_object();
        json_object_object_add(session, "authenticated", json_object_new_boolean(1));
        return response_json(conn, 200, session);
    }
    if (!strncmp(path,"/api/codex/login/",17) || !strncmp(path,"/api/proxy/subscription/",24))
        return onboarding_api(conn,path,method);
    if (read && !strcmp(path,"/assets/onboard.js")) return asset(conn,"onboard.js","text/javascript; charset=utf-8");
    if (read && !strcmp(path,"/assets/onboard.css")) return asset(conn,"onboard.css","text/css; charset=utf-8");
    if (!strcmp(path,"/api/usb")) return usb_handle(conn,network);
    if (!strncmp(path,CODEX_IMAGE_ROUTE,sizeof(CODEX_IMAGE_ROUTE)-1))
        return read ? codex_image_handle(conn,path + sizeof(CODEX_IMAGE_ROUTE)-1) :
            failure(conn,405,"图片接口仅供预览");
    if (!strncmp(path,CODEX_ATTACHMENT_ROUTE,sizeof(CODEX_ATTACHMENT_ROUTE)-1))
        return codex_attachment_handle(conn,path + sizeof(CODEX_ATTACHMENT_ROUTE)-1);
    if (dav) return files_handle(conn, "/webdav");
    if (file_api) return files_handle(conn, "/api/files");
    if (!strncmp(path, "/api/qq/", 8)) return qq_handle(conn,path,method);
    if (!strncmp(path, "/api/proxy/domains", 18)) return proxy_domains(conn,path,method);
    if (read && !strcmp(path, "/assets/codex.js")) return asset(conn, "codex-ui.js", "text/javascript; charset=utf-8");
    if (read && !strcmp(path, "/terminal-assets/xterm.js")) return asset(conn, "terminal-assets/xterm.js", "text/javascript; charset=utf-8");
    if (read && !strcmp(path, "/terminal-assets/xterm.css")) return asset(conn, "terminal-assets/xterm.css", "text/css; charset=utf-8");
    if (read && (!strcmp(path, "/api/codex/socket") || !strcmp(path, "/api/services/ssh"))) return 0;
    return device_handle(conn);
}

static void stop(int sig) { (void)sig; stopping = 1; }
static int log_message(const struct mg_connection *conn, const char *message) {
    (void)conn;
    fprintf(stderr, "%s\n", message);
    return 1;
}

int main(int argc, char **argv) {
    int refresh_prompt = argc==3 && !strcmp(argv[1],"--refresh-qq-prompt");
    if (!refresh_prompt && (argc < 4 || argc > 5)) {
        fprintf(stderr, "Usage: codexlink-c CERT_PEM PUBLIC_DIR STATE_DIR [LISTENING_PORTS]\n       codexlink-c --refresh-qq-prompt all|THREAD_ID\n");
        return 2;
    }
    umask(0077);
    public_root = argv[2];
    state_root = refresh_prompt ? "/var/lib/codexlink" : argv[3];
    fixture_mode = argc == 5;
    void *crypto = dlopen("libcrypto.so.1.1", RTLD_NOW);
    if (!crypto) return 2;
    sha256 = dlsym(crypto, "EVP_sha256");
    sha256_bytes = dlsym(crypto, "SHA256");
    derive = dlsym(crypto, "PKCS5_PBKDF2_HMAC");
    decode = dlsym(crypto, "EVP_DecodeBlock");
    random_bytes = dlsym(crypto, "RAND_bytes");
    compare = dlsym(crypto, "CRYPTO_memcmp");
    if (!sha256 || !sha256_bytes || !derive || !decode || !random_bytes || !compare) return 2;
    if (refresh_prompt) {
        if (!qq_prompt_refresh(argv[2])) {
            perror("Cannot refresh QQ prompt");
            return 1;
        }
        puts("QQ prompt refresh scheduled.");
        return 0;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    if (auth_start() < 0 || device_start() < 0) return 2;
    const char *options[] = {
        "listening_ports", fixture_mode ? argv[4] : "80,443s,[::]:80,[::]:443s",
        "ssl_certificate", argv[1], "ssl_protocol_version", "4",
        "num_threads", "16", "tcp_nodelay", "1", "enable_keep_alive", "yes",
        "keep_alive_timeout_ms", "5000", "request_timeout_ms", "120000", NULL
    };
    mg_init_library(MG_FEATURES_TLS | MG_FEATURES_WEBSOCKET);
    struct mg_callbacks callbacks = {.begin_request = dispatch, .log_message = log_message};
    struct mg_context *server = mg_start(&callbacks, NULL, options);
    if (!server) { device_stop(); return 3; }
    websockets_register(server);
    qq_start();
    usb_start();
    while (!stopping) sleep(1);
    mg_stop(server);
    usb_stop();
    qq_stop();
    mg_exit_library();
    device_stop();
    return 0;
}
