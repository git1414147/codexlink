static int onboarding_api(struct mg_connection *conn,const char *path,const char *method) {
    const int auth = !strncmp(path,"/api/codex/login/",17);
    const char *action = path + (auth ? 17 : strlen("/api/proxy/subscription/"));
    const int status = !strcmp(action,"status");
    if (!status && strcmp(method,"POST")) return failure(conn,405,"此操作仅供管理员提交");
    if (status && strcmp(method,"GET") && strcmp(method,"HEAD")) return failure(conn,405,"请求方式无效");
    if (!status && (auth ? (strcmp(action,"start") && strcmp(action,"cancel")) :
        (strcmp(action,"save") && strcmp(action,"refresh") && strcmp(action,"select") && strcmp(action,"latency")))) return failure(conn,404,"没有此操作");
    json_object *form=status ? NULL : request_json(conn);
    if (!status && !form) return failure(conn,400,"请求格式无效");
    const char *const argv[]={"/usr/bin/python3",auth ? "/usr/local/lib/codexlink-c/onboarding/account.py" :
        "/usr/local/lib/codexlink-c/onboarding/subscriptions.py",action,NULL};
    size_t capacity=auth ? 8192 : 1024*1024;
    char *output=calloc(1,capacity);
    if (!output) { if (form) json_object_put(form); return failure(conn,503,"设备内存不足"); }
    int err=run(argv,form ? json_object_to_json_string_ext(form,JSON_C_TO_STRING_PLAIN) : NULL,output,capacity,50);
    if (form) json_object_put(form);
    json_object *result=json_tokener_parse(output);
    free(output);
    if (!result || !json_object_is_type(result,json_type_object)) {
        if(result) json_object_put(result);
        return failure(conn,503,"设备服务未响应，请稍后重试");
    }
    return response_json(conn,err ? (auth ? 503 : 400) : 200,result);
}

