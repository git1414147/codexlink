#ifndef CODEXLINK_QQ_WIRE_H
#define CODEXLINK_QQ_WIRE_H
#include "site.h"
#include <curl/curl.h>

typedef struct {
    int fd;
    CURL *tls;
} qq_wire;

int qq_wire_init(void);
int qq_wire_open_app(qq_wire *wire);
int qq_wire_open_gateway(qq_wire *wire, const char *gateway, const char *authorization);
void qq_wire_close(qq_wire *wire);
int qq_wire_send(qq_wire *wire, json_object *body);
int qq_wire_read(qq_wire *wire, json_object **body, int idle_ms, size_t limit);
long qq_http(const char *url, const char *authorization, const char *app_id, json_object *message, json_object **response);
long long qq_monotime(void);
int qq_thread_id(const char *id);
int qq_thread_exists(const char *thread);
enum qq_permission { QQ_ALLOW, QQ_DENY, QQ_ASK };

typedef struct {
    char model[128];
    char effort[12];
    enum qq_permission permission;
} qq_settings;

struct qq_callbacks {
    int (*current)(void *);
    int (*ask)(void *, const char *description);
    int (*decision)(void *);
    void (*clear)(void *);
};

int qq_codex_settings_valid(const qq_settings *settings);
char *qq_codex_reply(const char *thread, const char *text, const qq_settings *settings,
                     const struct qq_callbacks *callbacks, void *context);

#endif
