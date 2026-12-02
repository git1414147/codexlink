#define _GNU_SOURCE
#include "site.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SESSION_CODEX, SESSION_SSH };
struct session {
    struct mg_connection *browser;
    int kind, fd, started;
    pid_t child;
    pthread_t reader;
    pthread_mutex_t lock;
    json_object *questions;
    char ssh_directory[PATH_MAX];
};

static pthread_mutex_t limits = PTHREAD_MUTEX_INITIALIZER;
static int used[2];

static int send_all(int fd, const void *bytes, size_t length) {
    const char *p = bytes;
    while (length) {
        ssize_t n = send(fd, p, length, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

static int receive_all(int fd, void *bytes, size_t length) {
    char *p = bytes;
    while (length) {
        ssize_t n = recv(fd, p, length, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

static int dial_codex(void) {
    const char *path = "/run/codexlink-codex/app-server.sock";
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    struct stat info;
    struct passwd *user = getpwnam("codex");
    if (!user || stat(path, &info) < 0 || !S_ISSOCK(info.st_mode) || user->pw_uid != info.st_uid) return -1;
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval timeout = {6, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    const char hello[] = "GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (connect(fd, (const struct sockaddr *)&address, sizeof(address)) < 0 || send_all(fd, hello, sizeof(hello)-1) < 0)
        goto failed;
    char response[4096];
    for (size_t i = 0; i < sizeof(response); i++) {
        if (receive_all(fd, response + i, 1) < 0) goto failed;
        if (i >= 3 && !memcmp(response + i - 3, "\r\n\r\n", 4)) {
            if (i >= 12 && !memcmp(response, "HTTP/1.1 101 ", 13)) {
                timeout.tv_sec = 0;
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                return fd;
            }
            break;
        }
    }
failed:
    close(fd);
    return -1;
}

static int frame_send(struct session *s, unsigned char opcode, const char *content, size_t length) {
    unsigned char data[FILE_BUFFER], header[14];
    size_t header_size = 2;
    header[0] = 128 | opcode;
    if (length < 126) header[1] = 128 | (unsigned char)length;
    else if (length <= 65535) {
        header[1] = 128 | 126;
        header[2] = (unsigned char)(length >> 8);
        header[3] = (unsigned char)length;
        header_size = 4;
    } else {
        header[1] = 255;
        for (int i = 0; i < 8; i++) header[i+2] = (unsigned char)((uint64_t)length >> (56 - 8*i));
        header_size = 10;
    }
    unsigned char *mask = header + header_size;
    if (!random_data(mask, 4)) return -1;
    if (send_all(s->fd, header, header_size + 4) < 0) return -1;
    for (size_t offset = 0; offset < length;) {
        size_t n = length - offset < sizeof(data) ? length - offset : sizeof(data);
        for (size_t i = 0; i < n; i++) data[i] = (unsigned char)content[offset+i] ^ mask[(offset+i)&3];
        if (send_all(s->fd, data, n) < 0) return -1;
        offset += n;
    }
    return 0;
}

static json_object *value(json_object *obj, const char *key) {
    json_object *v = NULL;
    if (obj && json_object_is_type(obj, json_type_object)) json_object_object_get_ex(obj, key, &v);
    return v;
}

static int forward_json(struct session *s, json_object *obj, int browser) {
    const char *data = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    int result;
    if (browser) result = mg_websocket_write(s->browser, MG_WEBSOCKET_OPCODE_TEXT, data, strlen(data)) > 0 ? 0 : -1;
    else {
        pthread_mutex_lock(&s->lock);
        result = frame_send(s, 1, data, strlen(data));
        pthread_mutex_unlock(&s->lock);
    }
    json_object_put(obj);
    return result;
}

static int rpc_error(struct session *s, json_object *id, int code, const char *message, int browser) {
    json_object *obj = json_object_new_object(), *error = json_object_new_object();
    json_object_object_add(obj, "id", json_object_get(id));
    json_object_object_add(error, "code", json_object_new_int(code));
    json_object_object_add(error, "message", json_object_new_string(message));
    json_object_object_add(obj, "error", error);
    return forward_json(s, obj, browser);
}

/* Item list pages carry an index for the UI. Single-item reads keep the full output. */
static int compact_item_page(json_object *result) {
    json_object *entries = value(result, "data"), *cursor;
    if (!json_object_is_type(entries, json_type_array) ||
        !json_object_object_get_ex(result, "backwardsCursor", &cursor)) return 0;
    int changed = 0;
    for (size_t i = 0; i < json_object_array_length(entries); i++) {
        json_object *entry = json_object_array_get_idx(entries,i), *item = value(entry,"item");
        if (!item || !value(entry,"turnId")) continue;
        const char *type = json_text(item,"type");
        const char *tools[] = {"commandExecution","mcpToolCall","dynamicToolCall","functionCallOutput",
            "fileChange","webSearch","collabAgentToolCall","subAgentActivity",NULL};
        int tool = 0;
        while (tools[tool] && strcmp(type,tools[tool])) tool++;
        if (!tools[tool]) continue;
        json_object *brief = json_object_new_object();
        const char *fields[] = {"id","type","status","command","tool","name","query",NULL};
        for (size_t j = 0; fields[j]; j++) {
            const char *text = json_text(item,fields[j]);
            if (!*text) continue;
            size_t n = strlen(text);
            if (n > 180 && j > 2) {
                n = 180;
                while (n && ((unsigned char)text[n] & 0xc0) == 0x80) n--;
            }
            json_object_object_add(brief,fields[j],json_object_new_string_len(text,n));
        }
        json_object_object_add(entry,"item",brief);
        json_object_object_add(entry,"outputDeferred",json_object_new_boolean(1));
        changed = 1;
    }
    return changed;
}

static int receive_codex_message(struct session *s, const char *data, size_t length) {
    json_object *obj = json_tokener_parse(data);
    if (!obj) return -1;
    const char *method = json_text(obj, "method");
    json_object *id = value(obj, "id"), *params = value(obj, "params");
    int result = 0;
    if (id && !*method) computer_context_result(s,json_object_to_json_string_ext(id,JSON_C_TO_STRING_PLAIN),
        value(obj,"result") && !value(obj,"error"));
    if (id && *method) {
        json_object *questions = value(params, "questions");
        if (!strcmp(method, "item/tool/requestUserInput") && json_object_is_type(questions, json_type_array) &&
            json_object_array_length(questions) && json_object_array_length(questions) <= 32) {
            const char *key = json_object_to_json_string_ext(id, JSON_C_TO_STRING_PLAIN);
            pthread_mutex_lock(&s->lock);
            json_object_object_add(s->questions, key, json_object_get(questions));
            pthread_mutex_unlock(&s->lock);
        } else if (!strcmp(method,"item/commandExecution/requestApproval") ||
                   !strcmp(method,"item/fileChange/requestApproval") ||
                   !strcmp(method,"item/permissions/requestApproval")) {
            /* QQ turns route these requests to the paired QQ account. */
            json_object_put(obj);
            return 0;
        } else {
            result = rpc_error(s, id, -32601, "Unsupported interactive request", 0);
            json_object_put(obj);
            return result;
        }
    } else if (!strcmp(method, "thread/deleted")) {
        qq_unbind_deleted_thread(json_text(params,"threadId"));
    } else if (!strcmp(method, "serverRequest/resolved")) {
        json_object *request = value(params, "requestId");
        if (request) {
            pthread_mutex_lock(&s->lock);
            json_object_object_del(s->questions, json_object_to_json_string_ext(request, JSON_C_TO_STRING_PLAIN));
            pthread_mutex_unlock(&s->lock);
        }
    }
    if (id && compact_item_page(value(obj,"result"))) return forward_json(s,obj,1);
    result = mg_websocket_write(s->browser, MG_WEBSOCKET_OPCODE_TEXT, data, length) <= 0 ? -1 : 0;
    json_object_put(obj);
    return result;
}

static void *relay_codex(void *pointer) {
    struct session *s = pointer;
    char *message = NULL;
    size_t total = 0;
    for (;;) {
        unsigned char header[2], extra[8];
        if (receive_all(s->fd, header, sizeof(header)) < 0 || (header[1] & 128)) break;
        unsigned char op = header[0] & 15;
        int final = (header[0] & 128) != 0;
        uint64_t size = header[1] & 127;
        if (size == 126 || size == 127) {
            int n = size == 126 ? 2 : 8;
            if (receive_all(s->fd, extra, (size_t)n) < 0) break;
            size = 0;
            for (int i = 0; i < n; i++) size = size << 8 | extra[i];
        }
        if (op >= 8) {
            if (size > 125) break;
            char control[125];
            if (receive_all(s->fd, control, (size_t)size) < 0 || op == 8) break;
            if (op == 9) {
                pthread_mutex_lock(&s->lock);
                frame_send(s, 10, control, (size_t)size);
                pthread_mutex_unlock(&s->lock);
            }
            continue;
        }
        if (size > (8U << 20) - total || (op != 0 && op != 1)) break;
        char *buffer = realloc(message, total + (size_t)size + 1);
        if (!buffer) break;
        message = buffer;
        if (receive_all(s->fd, message + total, (size_t)size) < 0) break;
        total += (size_t)size;
        if (final) {
            message[total] = 0;
            if (receive_codex_message(s, message, total) < 0) break;
            total = 0;
            free(message);
            message = NULL;
        }
    }
    free(message);
    mg_websocket_write(s->browser, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
    return NULL;
}

static const struct { const char *method, *fields; } allowed[] = {
    {"thread/list","cursor limit projectId archived sortKey useStateDbOnly"}, {"thread/read","threadId includeTurns"},
    {"thread/turns/list","threadId cursor limit sortDirection itemsView"}, {"thread/resume","threadId"},
    {"thread/items/list","threadId turnId cursor limit deferOutput"},
    {"thread/items/read","threadId turnId itemIds"},
    {"thread/start","cwd projectId model"}, {"thread/delete","threadId"}, {"thread/name/set","threadId name"},
    {"thread/unarchive","threadId"}, {"model/list","cursor limit"}, {"account/rateLimits/read",""}, {"account/read",""},
    {"project/list","cursor limit"}, {"project/create","name roots idempotencyKey"}, {"project/delete","projectId"},
    {"turn/start","threadId input clientUserMessageId model effort"},
    {"turn/steer","threadId input clientUserMessageId expectedTurnId"}, {"turn/interrupt","threadId turnId"}
};

static void flag(json_object *obj, const char *name, int enabled) {
    json_object_object_add(obj, name, json_object_new_boolean(enabled));
}

static int codex_answer(struct session *s, json_object *id, json_object *params) {
    json_object *request = value(params, "requestId"), *answers = value(params, "answers");
    if (!request || !json_object_is_type(answers, json_type_object))
        return rpc_error(s, id, -32602, "请回答弹窗中的所有问题", 1);
    const char *key = json_object_to_json_string_ext(request, JSON_C_TO_STRING_PLAIN);
    pthread_mutex_lock(&s->lock);
    json_object *questions = value(s->questions, key);
    int valid = questions && json_object_array_length(questions) == (size_t)json_object_object_length(answers);
    for (size_t i = 0; valid && i < json_object_array_length(questions); i++) {
        const char *qid = json_text(json_object_array_get_idx(questions, i), "id");
        json_object *item = value(value(answers, qid), "answers");
        json_object *answer = json_object_is_type(item, json_type_array) && json_object_array_length(item) == 1 ?
            json_object_array_get_idx(item, 0) : NULL;
        if (!json_object_is_type(answer, json_type_string) || json_object_get_string_len(answer) < 1 ||
            json_object_get_string_len(answer) > 10000) valid = 0;
    }
    if (valid) json_object_object_del(s->questions, key);
    pthread_mutex_unlock(&s->lock);
    if (!valid) return rpc_error(s, id, -32602, "请回答弹窗中的所有问题", 1);
    json_object *result = json_object_new_object(), *packet = json_object_new_object();
    json_object_object_add(result, "answers", json_object_get(answers));
    json_object_object_add(packet, "result", result);
    json_object_object_add(packet, "id", json_object_get(request));
    if (forward_json(s, packet, 0) < 0) return -1;
    json_object *reply = json_object_new_object();
    json_object_object_add(reply, "id", json_object_get(id));
    json_object_object_add(reply, "result", json_object_new_object());
    return forward_json(s, reply, 1);
}

json_object *codex_input(json_object *input) {
    if (!json_object_is_type(input, json_type_array)) return NULL;
    size_t count = json_object_array_length(input);
    if (!count || count > CODEX_ATTACHMENT_COUNT + 1) return NULL;
    json_object *clean = json_object_new_array();
    int has_text = 0;
    for (size_t i = 0; i < count; i++) {
        json_object *item = json_object_array_get_idx(input, i);
        const char *type = json_text(item, "type");
        if (!strcmp(type, "text")) {
            const char *text = json_text(item, "text");
            if (has_text || !*text || strlen(text) > 100000) goto invalid;
            has_text = 1;
            json_object *plain = json_object_new_object();
            json_object_object_add(plain, "type", json_object_new_string("text"));
            json_object_object_add(plain, "text", json_object_new_string(text));
            json_object_object_add(plain, "text_elements", json_object_new_array());
            json_object_array_add(clean, plain);
        } else if (!strcmp(type, "attachment")) {
            char path[PATH_MAX];
            int image;
            if (!codex_attachment_path(json_text(item, "id"), path, sizeof(path), &image)) goto invalid;
            json_object *part = json_object_new_object();
            if (image) {
                json_object_object_add(part, "type", json_object_new_string("localImage"));
                json_object_object_add(part, "path", json_object_new_string(path));
            } else {
                json_object *name = json_object_new_string(path);
                char description[PATH_MAX * 2];
                snprintf(description, sizeof(description), "<codexlink_file>%s</codexlink_file>",
                    json_object_to_json_string_ext(name, JSON_C_TO_STRING_PLAIN));
                json_object_put(name);
                json_object_object_add(part, "type", json_object_new_string("text"));
                json_object_object_add(part, "text", json_object_new_string(description));
                json_object_object_add(part, "text_elements", json_object_new_array());
            }
            json_object_array_add(clean, part);
        } else goto invalid;
    }
    if (count <= CODEX_ATTACHMENT_COUNT || has_text) return clean;
invalid:
    json_object_put(clean);
    return NULL;
}

static int send_codex(struct session *s, json_object *message) {
    const char *method = json_text(message, "method");
    json_object *id = value(message, "id"), *params = value(message, "params");
    if (!*method) return -1;
    if (id && !strcmp(method, "codexlink/answer")) return codex_answer(s, id, params);
    if (!id && !strcmp(method, "initialized")) {
        json_object *note = json_object_new_object();
        json_object_object_add(note, "method", json_object_new_string(method));
        return forward_json(s, note, 0);
    }
    if (!id) return 0;
    const char *fields = NULL;
    for (size_t i = 0; i < sizeof(allowed)/sizeof(allowed[0]); i++)
        if (!strcmp(method, allowed[i].method)) fields = allowed[i].fields;
    if (!fields && strcmp(method, "initialize"))
        return rpc_error(s, id, -32601, "不支持该 Codex 操作", 1);
    json_object *confirmed = value(params, "confirm");
    if ((!strcmp(method, "thread/delete") || !strcmp(method, "project/delete")) &&
        (!json_object_is_type(confirmed, json_type_boolean) || !json_object_get_boolean(confirmed)))
        return rpc_error(s, id, -32602, "需要确认删除", 1);
    if (!strcmp(method,"thread/delete")) {
        const char *thread=json_text(params,"threadId");
        if (!*thread) return rpc_error(s,id,-32602,"缺少对话编号",1);
        /* Finish the binding update even if the browser disconnects during deletion. */
        json_object *deleted=codex_delete_thread(thread);
        if (!deleted) return rpc_error(s,id,-32000,"未能确认对话是否已删除",1);
        json_object_object_add(deleted,"id",json_object_get(id));
        json_object *result=value(deleted,"result");
        if (!value(deleted,"error") && json_object_is_type(result,json_type_object) && !qq_unbind_deleted_thread(thread))
            json_object_object_add(result,"qqUnbindFailed",json_object_new_boolean(1));
        return forward_json(s,deleted,1);
    }
    json_object *out = json_object_new_object();
    if (!strcmp(method, "initialize")) {
        json_object_object_add(out, "clientInfo", json_tokener_parse("{\"name\":\"codexlink\",\"title\":\"CodexLink\",\"version\":\"1.0\"}"));
        json_object_object_add(out, "capabilities", json_tokener_parse("{\"experimentalApi\":true}"));
    } else {
        char keys[128], *save;
        snprintf(keys, sizeof(keys), "%s", fields);
        for (char *key = strtok_r(keys, " ", &save); key; key = strtok_r(NULL, " ", &save)) {
            json_object *item = value(params, key);
            if (item) json_object_object_add(out, key, json_object_get(item));
        }
    }
    if (!strcmp(method, "model/list")) flag(out, "includeHidden", 0);
    if (!strcmp(method, "thread/list")) {
        flag(out, "currentAccountOnly", 1);
    }
    if (!strcmp(method, "thread/start") || !strcmp(method, "thread/resume")) {
            json_object_object_add(out, "developerInstructions", json_object_new_string(
                "CodexLink can show images inline. To send an image to the user, copy the PNG, JPEG, GIF or WebP "
                "file to " CODEX_IMAGE_DIRECTORY "/ with a unique simple filename and include a Markdown image "
                "such as ![Description](" CODEX_IMAGE_ROUTE "example.png) in your reply. "
                "<codexlink_file> contains the local path of a file attached by the user. Read it as needed."));
        json_object_object_add(out, "approvalPolicy", json_object_new_string("never"));
        json_object_object_add(out, "sandbox", json_object_new_string("danger-full-access"));
        if (!strcmp(method, "thread/start")) {
            if (!value(out, "cwd")) json_object_object_add(out, "cwd", json_object_new_string("/home/codex/Documents"));
            flag(out, "ephemeral", 0);
        } else flag(out, "excludeTurns", 1);
    }
    if (!strcmp(method, "turn/start") || !strcmp(method, "turn/steer")) {
        json_object *clean = codex_input(value(out, "input"));
        if (!clean) {
            json_object_put(out);
            return rpc_error(s, id, -32602, "请输入消息或选择有效的聊天附件", 1);
        }
        if (computer_input_context(clean,json_text(out,"threadId"),s,
                                  json_object_to_json_string_ext(id,JSON_C_TO_STRING_PLAIN))<0) {
            json_object_put(clean);
            json_object_put(out);
            return rpc_error(s,id,-32000,"电脑控制提示尚未确认，请稍后重试",1);
        }
        json_object_object_add(out, "input", clean);
        if (!strcmp(method, "turn/start")) {
            json_object_object_add(out, "approvalPolicy", json_object_new_string("never"));
            json_object_object_add(out, "sandboxPolicy", json_tokener_parse("{\"type\":\"dangerFullAccess\"}"));
        } else {
            json_object *marker = json_object_new_object();
            json_object_object_add(marker, "type", json_object_new_string("text"));
            json_object_object_add(marker, "text", json_object_new_string("<codexlink_append/>"));
            json_object_object_add(marker, "text_elements", json_object_new_array());
            json_object_array_add(clean, marker);
        }
    }
    json_object *packet = json_object_new_object();
    json_object_object_add(packet, "id", json_object_get(id));
    json_object_object_add(packet, "method", json_object_new_string(method));
    json_object_object_add(packet, "params", out);
    return forward_json(s, packet, 0);
}

static void resize_terminal(int fd, json_object *message) {
    int rows = json_object_get_int(value(message, "Rows")), columns = json_object_get_int(value(message, "Columns"));
    if (rows < 5 || rows > 100) rows = 17;
    if (columns < 20 || columns > 240) columns = 80;
    struct winsize size = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)columns};
    ioctl(fd, TIOCSWINSZ, &size);
}

static void *relay_terminal(void *pointer) {
    struct session *s = pointer;
    char buffer[16384];
    for (;;) {
        ssize_t count = read(s->fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0 || mg_websocket_write(s->browser, MG_WEBSOCKET_OPCODE_BINARY, buffer, (size_t)count) <= 0) break;
    }
    mg_websocket_write(s->browser, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
    return NULL;
}

static int start_terminal(struct session *s, json_object *message) {
    char user[32], identity[PATH_MAX];
    if (!auth_name(user, sizeof(user)) || !strcmp(user, "root") ||
        !state_path(identity, sizeof(identity), "web-ssh-key") || access(identity, R_OK)) {
        const char error[] = "网页 SSH 密钥或管理账号不可用\r\n";
        mg_websocket_write(s->browser, MG_WEBSOCKET_OPCODE_BINARY, error, sizeof(error)-1);
        return -1;
    }
    strcpy(s->ssh_directory, "/tmp/codexlink-ssh.XXXXXX");
    if (!mkdtemp(s->ssh_directory)) { *s->ssh_directory = 0; return -1; }
    char known[PATH_MAX + 32], line[1000];
    snprintf(known, sizeof(known), "%s/known_hosts", s->ssh_directory);
    FILE *key = fopen("/etc/ssh/ssh_host_ed25519_key.pub", "r");
    if (!key) return -1;
    int read = fgets(line, sizeof(line), key) != NULL && !strncmp(line, "ssh-ed25519 ", 12);
    fclose(key);
    if (!read) return -1;
    char hostkey[1100];
    int length = snprintf(hostkey, sizeof(hostkey), "[127.0.0.1]:2222 %s", line);
    if (write_atomic(known, hostkey, (size_t)length) < 0) return -1;
    char host_arg[PATH_MAX + 70];
    snprintf(host_arg, sizeof(host_arg), "UserKnownHostsFile=%s", known);
    char *const args[] = {"/usr/bin/ssh", "-tt", "-F", "/dev/null", "-p", "2222", "-o", host_arg,
        "-o", "GlobalKnownHostsFile=/dev/null", "-o", "StrictHostKeyChecking=yes", "-o", "ConnectTimeout=5",
        "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes", "-o", "PreferredAuthentications=publickey",
        "-i", identity, "-l", user, "127.0.0.1", NULL};
    char *const env[] = {"TERM=xterm-256color", NULL};
    s->child = forkpty(&s->fd, NULL, NULL, NULL);
    if (!s->child) {
        execve(args[0], args, env);
        _exit(127);
    }
    if (s->child < 0) return -1;
    fcntl(s->fd, F_SETFD, FD_CLOEXEC);
    resize_terminal(s->fd, message);
    if (pthread_create(&s->reader, NULL, relay_terminal, s) != 0) return -1;
    s->started = 1;
    return 0;
}

static int handshaking(const struct mg_connection *connection, void *tag) {
    struct mg_connection *conn = (struct mg_connection *)connection;
    if (!mg_get_request_info(conn)->is_ssl || !codexlink_local_interface(conn) || !local_origin(conn, 1)) return 1;
    enum access_role role = auth_role(conn, 1);
    if (!role) return 1;
    int kind = (int)(intptr_t)tag;
    pthread_mutex_lock(&limits);
    if (used[kind] >= (kind == SESSION_CODEX ? 4 : 2)) {
        pthread_mutex_unlock(&limits);
        failure(conn, 429, "网页连接数已满");
        return 1;
    }
    used[kind]++;
    pthread_mutex_unlock(&limits);
    struct session *s = calloc(1, sizeof(*s));
    if (!s) {
        pthread_mutex_lock(&limits);
        used[kind]--;
        pthread_mutex_unlock(&limits);
        return 1;
    }
    s->fd = -1;
    s->browser = conn;
    s->kind = kind;
    pthread_mutex_init(&s->lock, NULL);
    s->questions = json_object_new_object();
    mg_set_user_connection_data(conn, s);
    return 0;
}

static void ready(struct mg_connection *conn, void *tag) {
    (void)tag;
    struct session *s = mg_get_user_connection_data(conn);
    if (!s || s->kind != SESSION_CODEX) return;
    s->fd = dial_codex();
    if (s->fd < 0 || pthread_create(&s->reader, NULL, relay_codex, s) != 0) {
        const char error[] = "{\"method\":\"codexlink/error\",\"params\":{\"message\":\"Codex 后台不可用\"}}";
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, error, sizeof(error)-1);
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, "", 0);
    } else s->started = 1;
}

static int data(struct mg_connection *conn, int bits, char *bytes, size_t length, void *tag) {
    (void)tag;
    struct session *s = mg_get_user_connection_data(conn);
    if (!s || !(bits & 128)) return 0;
    int op = bits & 15;
    if (s->kind == SESSION_SSH && s->started && op == MG_WEBSOCKET_OPCODE_BINARY) {
        if (length > 16384) return 0;
        while (length) {
            ssize_t n = write(s->fd, bytes, length);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return 0;
            bytes += n; length -= (size_t)n;
        }
        return 1;
    }
    if (op != MG_WEBSOCKET_OPCODE_TEXT || length > (s->kind == SESSION_SSH ? 16384 : 262144)) return 0;
    json_tokener *parser = json_tokener_new();
    json_object *obj = json_tokener_parse_ex(parser, bytes, (int)length);
    json_tokener_free(parser);
    if (!obj || !json_object_is_type(obj, json_type_object)) {
        if (obj) json_object_put(obj);
        return 0;
    }
    int result = 0;
    if (s->kind == SESSION_CODEX) {
        if (s->started) result = send_codex(s, obj) == 0;
    } else if (!s->started) result = start_terminal(s, obj) == 0;
    else { resize_terminal(s->fd, obj); result = 1; }
    json_object_put(obj);
    return result;
}

static void closed(const struct mg_connection *conn, void *tag) {
    (void)tag;
    struct session *s = mg_get_user_connection_data(conn);
    if (!s) return;
    mg_set_user_connection_data(conn, NULL);
    if (s->kind == SESSION_CODEX && s->fd >= 0) shutdown(s->fd, SHUT_RDWR);
    if (s->child > 0) kill(s->child, SIGHUP);
    if (s->fd >= 0 && s->kind == SESSION_SSH) close(s->fd);
    if (s->started) pthread_join(s->reader, NULL);
    if (s->fd >= 0 && s->kind == SESSION_CODEX) close(s->fd);
    if (s->child > 0) while (waitpid(s->child, NULL, 0) < 0 && errno == EINTR) {}
    if (s->ssh_directory[0]) {
        char path[PATH_MAX + 32];
        snprintf(path, sizeof(path), "%s/known_hosts", s->ssh_directory); unlink(path);
        rmdir(s->ssh_directory);
    }
    pthread_mutex_lock(&limits);
    used[s->kind]--;
    pthread_mutex_unlock(&limits);
    computer_context_result(s,NULL,0);
    pthread_mutex_destroy(&s->lock);
    json_object_put(s->questions);
    free(s);
}

void websockets_register(struct mg_context *server) {
    mg_set_websocket_handler(server, "/api/codex/socket", handshaking, ready, data, closed, (void *)(intptr_t)SESSION_CODEX);
    mg_set_websocket_handler(server, "/api/services/ssh", handshaking, ready, data, closed, (void *)(intptr_t)SESSION_SSH);
}
