#define _GNU_SOURCE
#include "site.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define STATE_LIMIT 2048
#define BAN_TIME (7 * 24 * 60 * 60)

struct account {
    char user[32];
    unsigned char salt[16], hash[32];
};

struct attempt {
    char address[INET6_ADDRSTRLEN + 12];
    unsigned failures;
    time_t expires, next, ban, accepted;
    unsigned char match[32];
};

static struct attempt states[STATE_LIMIT];
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
#define SESSION_TIME 28800
static struct web_session {
    char token[65];
    time_t ends;
} sessions[32];

static int from_hex(const char *in, unsigned char *out, size_t length) {
    if (strlen(in) != length * 2) return 0;
    for (size_t i = 0; i < length; i++) {
        char n[3] = {in[2*i], in[2*i+1], 0};
        if (!isxdigit((unsigned char)n[0]) || !isxdigit((unsigned char)n[1])) return 0;
        out[i] = (unsigned char)strtoul(n, NULL, 16);
    }
    return 1;
}

static void to_hex(const unsigned char *in, char *out, size_t length) {
    for (size_t i = 0; i < length; i++) snprintf(out + 2*i, 3, "%02x", in[i]);
}

static int load_account(struct account *account) {
    char path[PATH_MAX];
    if (!state_path(path, sizeof(path), "web-account.json")) return 0;
    json_object *obj = json_object_from_file(path);
    if (!obj) return 0;
    const char *name = json_text(obj, "User");
    int ok = *name && strlen(name) < sizeof(account->user) &&
        from_hex(json_text(obj, "Salt"), account->salt, sizeof(account->salt)) &&
        from_hex(json_text(obj, "Hash"), account->hash, sizeof(account->hash));
    if (ok) strcpy(account->user, name);
    json_object_put(obj);
    return ok;
}

int auth_configured(void) {
    char path[PATH_MAX];
    return state_path(path, sizeof(path), "web-account.json") && access(path, F_OK) == 0;
}

int auth_name(char *out, size_t size) {
    struct account account;
    if (!load_account(&account) || strlen(account.user) >= size) return 0;
    strcpy(out, account.user);
    return 1;
}

static int verify_account(const struct account *account, const char *user, const char *pass) {
    unsigned char actual[32];
    return strlen(pass) <= 128 && strcmp(account->user, user) == 0 &&
        password_hash(pass, account->salt, actual) &&
        constant_equal(actual, account->hash, sizeof(actual));
}

static struct attempt *find(const char *address, time_t now) {
    struct attempt *free_slot = NULL;
    for (size_t i = 0; i < STATE_LIMIT; i++) {
        struct attempt *item = &states[i];
        if (strcmp(item->address, address) == 0) return item;
        if (!free_slot && (!item->address[0] ||
                          (item->expires <= now && item->accepted <= now && item->ban <= now)))
            free_slot = item;
    }
    if (!free_slot || strlen(address) >= sizeof(free_slot->address)) return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    strcpy(free_slot->address, address);
    return free_slot;
}

static void save_blocks(time_t now) {
    char path[PATH_MAX];
    if (!state_path(path, sizeof(path), "login-blocks.json")) return;
    json_object *obj = json_object_new_object();
    for (size_t i = 0; i < STATE_LIMIT; i++) {
        if (states[i].ban <= now) continue;
        struct tm utc;
        char stamp[40];
        gmtime_r(&states[i].ban, &utc);
        strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
        json_object_object_add(obj, states[i].address, json_object_new_string(stamp));
    }
    const char *raw = json_object_to_json_string(obj);
    if (write_atomic(path, raw, strlen(raw)) != 0)
        fprintf(stderr, "Cannot persist login bans: %s\n", strerror(errno));
    json_object_put(obj);
}

int auth_start(void) {
    char path[PATH_MAX];
    if (!state_path(path, sizeof(path), "login-blocks.json")) return -1;
    json_object *obj = json_object_from_file(path);
    if (!obj) return access(path, F_OK) == -1 && errno == ENOENT ? 0 : -1;
    time_t now = time(NULL);
    json_object_object_foreach(obj, address, value) {
        struct tm utc = {0};
        unsigned char parsed[16];
        if (!inet_pton(AF_INET, address, parsed) && !inet_pton(AF_INET6, address, parsed)) continue;
        const char *stamp = json_object_get_string(value);
        if (!stamp || !strptime(stamp, "%Y-%m-%dT%H:%M:%S", &utc)) continue;
        time_t expires = timegm(&utc);
        struct attempt *item = expires > now ? find(address, now) : NULL;
        if (item) item->ban = expires;
    }
    json_object_put(obj);
    return 0;
}

/* The caller holds mutex while reading and updating the session table. */
static enum access_role session_cookie(struct mg_connection *conn, time_t now) {
    char value[80];
    const char *cookie = mg_get_header(conn, "Cookie");
    if (!cookie || mg_get_cookie(cookie, "codexlink-session", value, sizeof(value)) != 64) return 0;
    for (size_t i = 0; i < sizeof(sessions)/sizeof(sessions[0]); i++)
        if (sessions[i].ends > now && constant_equal(value, sessions[i].token, 64)) return ROLE_ADMIN;
    return ROLE_NONE;
}

static int send_session(struct mg_connection *conn, const unsigned char token[32]) {
    struct web_session *entries = sessions;
    struct web_session *slot = &entries[0];
    for (size_t i = 1; i < sizeof(sessions)/sizeof(sessions[0]); i++)
        if (entries[i].ends < slot->ends) slot = &entries[i];
    to_hex(token, slot->token, 32);
    slot->ends = time(NULL) + SESSION_TIME;
    char headers[225];
    snprintf(headers, sizeof(headers), "Set-Cookie: codexlink-session=%s; Path=/; "
             "Max-Age=%d; Secure; HttpOnly; SameSite=Strict\r\n", slot->token, SESSION_TIME);
    return reply(conn, 204, "application/json", headers, NULL, 0);
}

static void retry_response(struct mg_connection *conn, time_t left, int banned) {
    char header[80];
    snprintf(header, sizeof(header), "Retry-After: %lld\r\n", (long long)left);
    const char *message = banned ? "{\"error\":\"该 IP 连续登录失败 3 次，已封锁 7 天\"}" :
                                  "{\"error\":\"登录尝试过快，请稍后重试\"}";
    reply(conn, 429, "application/json", header, message, strlen(message));
}

struct decision {
    int status, banned;
    time_t wait;
    enum access_role role;
};

/* Login forms and Basic authentication share one rate limit per source address. */
static struct decision assess(struct mg_connection *conn, const char *user, const char *pass, int allow_session) {
    const char *host = mg_get_request_info(conn)->remote_addr;
    if (!strncmp(host, "::ffff:", 7)) host += 7;
    time_t now = time(NULL);
    struct decision result = {.status = 401};
    pthread_mutex_lock(&mutex);
    struct attempt *item = find(host, now);
    if (!item || item->ban > now)
        result = (struct decision){429, item != NULL, item ? item->ban - now : 60};
    else if (allow_session && (result.role = session_cookie(conn, now))) result.status = 200;
    else if (user) {
        struct account account;
        if (!load_account(&account)) result.status = 503;
        else {
            unsigned char input[192 + 32], signature[32];
            int size = snprintf((char *)input, 192, "%s:%s", user, pass);
            int hashed = size > 0 && size < 192;
            if (hashed) {
                memcpy(input + size, account.hash, sizeof(account.hash));
                hashed = hash_bytes(input, (size_t)size + sizeof(account.hash), signature);
            }
            int cached = item->accepted > now && hashed && constant_equal(signature, item->match, sizeof(signature));
            if (cached || (item->next <= now && verify_account(&account, user, pass))) {
                if (!cached) {
                    if (hashed) memcpy(item->match, signature, sizeof(signature));
                    item->accepted = hashed ? now + 300 : 0;
                }
                item->failures = 0;
                item->next = 0;
                result.status = 200;
                result.role = ROLE_ADMIN;
            } else if (item->next > now) result = (struct decision){429, 0, item->next - now};
            else {
                if (item->expires <= now) item->failures = 0;
                item->expires = now + 600;
                if (++item->failures >= 3) {
                    item->accepted = item->next = 0;
                    item->failures = 0;
                    item->ban = now + BAN_TIME;
                    memset(item->match, 0, sizeof(item->match));
                    save_blocks(now);
                    result = (struct decision){429, 1, BAN_TIME};
                } else item->next = now + (1 << (item->failures - 1));
            }
        }
    }
    pthread_mutex_unlock(&mutex);
    return result;
}

enum access_role auth_role(struct mg_connection *conn, int challenge) {
    const char *authorization = mg_get_header(conn, "Authorization");
    unsigned char data[192];
    int size = authorization && !strncasecmp(authorization, "Basic ", 6) ?
        base64_decode(data, authorization + 6, (int)sizeof(data) - 1) : 0;
    char *user = NULL, *pass = NULL;
    if (size > 0) {
        data[size] = 0;
        char *separator = strchr((char *)data, ':');
        if (separator && strlen((char *)data) == (size_t)size) {
            *separator = 0;
            user = (char *)data;
            pass = separator + 1;
        }
    }
    struct decision result = assess(conn, user, pass, 1);
    if (result.status == 200) return result.role;
    if (!challenge) return 0;
    if (result.status == 429) retry_response(conn, result.wait, result.banned);
    else if (result.status == 503) failure(conn, 503, "暂时无法读取登录配置");
    else {
        const char body[] = "{\"error\":\"请使用管理账号登录\"}";
        const char *browser = mg_get_header(conn, "X-OpenStick-Request");
        reply(conn, 401, "application/json", browser ? "" :
            "WWW-Authenticate: Basic realm=\"CodexLink\", charset=\"UTF-8\"\r\n", body, sizeof(body)-1);
    }
    return 0;
}

int auth_login(struct mg_connection *conn) {
    json_object *form = request_json(conn);
    if (!form) return failure(conn, 400, "请求格式无效");
    const char *user = json_text(form, "User"), *pass = json_text(form, "Password");
    if (!*user || strlen(user) > 31 || strchr(user, ':') ||
        (!*pass || strlen(pass) > 128)) {
        json_object_put(form);
        return failure(conn, 400, "请输入有效的用户名和密码");
    }
    struct decision result = assess(conn, user, pass, 0);
    json_object_put(form);
    if (result.status == 429) {
        retry_response(conn, result.wait, result.banned);
        return 429;
    }
    if (result.status == 503) return failure(conn, 503, "暂时无法读取登录配置");
    if (result.status != 200) return failure(conn, 401, "用户名或密码错误");
    unsigned char token[32];
    if (!random_data(token, sizeof(token))) return failure(conn, 503, "暂时无法建立会话");
    pthread_mutex_lock(&mutex);
    int response = send_session(conn, token);
    pthread_mutex_unlock(&mutex);
    return response;
}

static int valid_user(const char *name) {
    if (!*name || strlen(name) > 31 || !strcmp(name, "root") ||
        !((*name >= 'a' && *name <= 'z') || *name == '_')) return 0;
    for (const char *p = name; *p; p++)
        if (!(*p >= 'a' && *p <= 'z') && !isdigit((unsigned char)*p) && *p != '_' && *p != '-') return 0;
    return 1;
}

int auth_setup(struct mg_connection *conn) {
    json_object *form = request_json(conn);
    if (!form) return failure(conn, 400, "请求格式无效");
    const char *name = json_text(form, "User"), *password = json_text(form, "Password");
    size_t size = strlen(password);
    int result;
    if (!valid_user(name) || size < 6 || size > 128 || strspn(password,
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") != size) {
        json_object_put(form);
        return failure(conn, 400, "用户名格式无效或密码不是 6–128 位英文字母数字");
    }
    pthread_mutex_lock(&mutex);
    if (auth_configured() || getpwnam(name)) {
        result = failure(conn, 409, "设备已完成设置或用户名已存在");
    } else {
        char path[PATH_MAX], hex_salt[33], hex_digest[65], credentials[167];
        unsigned char salt[16], digest[32], cookie[32];
        const char *create[] = {"/usr/sbin/useradd", "-m", "-s", "/bin/bash", "-G", "sudo", "--", name, NULL};
        const char *set[] = {"/usr/sbin/chpasswd", NULL};
        const char *remove[] = {"/usr/sbin/userdel", "--", name, NULL};
        if (!state_path(path, sizeof(path), "web-account.json") ||
            !random_data(salt, sizeof(salt)) || !random_data(cookie, sizeof(cookie)) ||
            !password_hash(password, salt, digest)) {
            result = failure(conn, 500, "暂时无法创建账号");
        } else if (!fixture_mode && run(create, NULL, NULL, 0, 12) != 0) {
            result = failure(conn, 500, "创建 Debian 用户失败");
        } else {
            snprintf(credentials, sizeof(credentials), "%s:%s\n", name, password);
            to_hex(salt, hex_salt, sizeof(salt));
            to_hex(digest, hex_digest, sizeof(digest));
            json_object *account = json_object_new_object();
            json_object_object_add(account, "User", json_object_new_string(name));
            json_object_object_add(account, "Salt", json_object_new_string(hex_salt));
            json_object_object_add(account, "Hash", json_object_new_string(hex_digest));
            const char *raw = json_object_to_json_string(account);
            if ((!fixture_mode && run(set, credentials, NULL, 0, 12) != 0) ||
                write_atomic(path, raw, strlen(raw)) < 0) {
                if (!fixture_mode) run(remove, NULL, NULL, 0, 12);
                result = failure(conn, 500, "无法保存管理账号");
            } else {
                result = send_session(conn, cookie);
            }
            json_object_put(account);
        }
    }
    pthread_mutex_unlock(&mutex);
    json_object_put(form);
    return result;
}
