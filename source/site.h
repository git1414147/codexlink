#ifndef CODEXLINK_SITE_H
#define CODEXLINK_SITE_H

#include "civetweb.h"
#include <json-c/json.h>
int computer_input_context(json_object *input, const char *thread, const void *owner, const char *id);
void computer_context_result(const void *owner, const char *id, int accepted);
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define USB_LAN_IFACE "cxusb0"
#define USB_LAN_ADDRESS "192.168.74.1"
#define USB_LAN_SUBNET 0xc0a84a00u
#define WIFI_LAN_ACCESS 3
#define USB_LAN_ACCESS 4

#define CODEX_IMAGE_ROUTE "/api/codex/images/"
#define CODEX_IMAGE_DIRECTORY "/var/lib/codexlink-images"
#define CODEX_ATTACHMENT_ROUTE "/api/codex/attachments/"
#define CODEX_ATTACHMENT_DIRECTORY "/var/lib/codexlink-attachments"
#define CODEX_ATTACHMENT_COUNT 8

#define FILE_BUFFER 32768
#define MAX_UPLOAD (64 * 1024 * 1024)

extern const char *state_root;
extern int fixture_mode;

int reply(struct mg_connection *conn, int status, const char *type, const char *headers,
          const void *body, size_t size);
int file_reply(struct mg_connection *conn, int status, const char *type, const char *headers,
               int fd, off_t start, off_t length);
int failure(struct mg_connection *conn, int status, const char *message);
int response_json(struct mg_connection *conn, int status, json_object *body);
json_object *request_json(struct mg_connection *conn);
const char *json_text(const json_object *object, const char *field);
int state_path(char *output, size_t size, const char *name);
int write_atomic(const char *path, const char *bytes, size_t length);
int local_origin(struct mg_connection *conn, int require_origin);
int codexlink_local_interface(const struct mg_connection *conn);
int constant_equal(const void *a, const void *b, size_t len);
int random_data(unsigned char *out, int length);
int password_hash(const char *password, const unsigned char salt[16], unsigned char digest[32]);
int hash_bytes(const void *bytes, size_t length, unsigned char digest[32]);
int base64_decode(unsigned char *result, const char *text, int max_length);
int run(const char *const args[], const char *input, char *output, size_t size, int timeout);

int auth_configured(void);
enum access_role { ROLE_NONE, ROLE_ADMIN };
enum access_role auth_role(struct mg_connection *conn, int challenge);
int auth_login(struct mg_connection *conn);
int auth_setup(struct mg_connection *conn);
int auth_name(char *out, size_t size);
int auth_start(void);
int files_handle(struct mg_connection *conn, const char *prefix);
int qq_publish_shared_files(const char *outbox, int *saved);
int codex_image_handle(struct mg_connection *conn, const char *name);
const char *codex_image_type(const char *name,int fd);
int store_attachment(const char *name,char *key,size_t capacity,int (*writer)(int,void *),void *context);
json_object *codex_input(json_object *input);
int codex_attachment_handle(struct mg_connection *conn, const char *key);
int codex_attachment_path(const char *key, char *path, size_t size, int *image);
int device_start(void);
void device_stop(void);
int device_handle(struct mg_connection *conn);
int device_navigation(struct mg_connection *conn, int network);
void usb_start(void);
void usb_stop(void);
int usb_handle(struct mg_connection *conn, int interface);
void websockets_register(struct mg_context *server);
int qq_prompt_refresh(const char *thread);
void qq_start(void);
void qq_stop(void);
int qq_unbind_deleted_thread(const char *thread);
json_object *codex_delete_thread(const char *thread);
int qq_handle(struct mg_connection *conn,const char *path,const char *method);
int proxy_domains(struct mg_connection *conn,const char *path,const char *method);

#endif
