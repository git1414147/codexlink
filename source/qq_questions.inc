/* Keep one QQ prompt visible at a time, including requests with several fields. */
static void drop_question(struct exchange *e,size_t index) {
    if (!index && e->question_due) {
        e->callbacks->dismiss(e->context);
        e->question_due=0;
    }
    json_object_array_del_idx(e->questions,index,1);
}

static void queue_questions(struct exchange *e,json_object *id,json_object *list,int asynchronous) {
    if (!e->questions || !id || !json_object_is_type(list,json_type_array) ||
        !json_object_array_length(list)) return;
    const char *key=json_object_to_json_string_ext(id,JSON_C_TO_STRING_PLAIN);
    json_object *seen=asynchronous ? e->seen_items : e->seen_requests;
    if (get(seen,key)) return;
    json_object_object_add(seen,key,json_object_new_boolean(1));
    json_object *q=json_object_new_object();
    json_object_object_add(q,"id",json_object_get(id));
    json_object_object_add(q,"list",json_object_get(list));
    json_object_object_add(q,"async",json_object_new_boolean(asynchronous));
    json_object_object_add(q,"answers",json_object_new_object());
    json_object_array_add(e->questions,q);
}

static void observe_item(struct exchange *e,json_object *item) {
    answer(e,item);
    if (!e->questions || strcmp(json_text(item,"type"),"agentMessage")) return;
    queue_questions(e,get(item,"id"),get(item,"questions"),1);
    const char *id=json_text(item,"id"), *text=json_text(item,"text");
    if (strcmp(json_text(item,"phase"),"commentary") || !*id || !*text || silent_reply(text) ||
        get(e->progress_ids,id)) return;
    json_object_object_add(e->progress_ids,id,json_object_new_boolean(1));
    /* Coalesce bursts while reserving the newest update for the next send. */
    size_t n=strlen(text);
    if (n>3200) { n=3200; while (n && ((unsigned char)text[n]&0xc0)==0x80) n--; }
    snprintf(e->progress,sizeof(e->progress),"进度：%.*s",(int)n,text);
}

static void observe_receipts(struct exchange *e,json_object *content) {
    if (!json_object_is_type(content,json_type_array)) return;
    const char *open="<send_user_message_question_reply>";
    for (size_t i=0;i<json_object_array_length(content);i++) {
        const char *s=json_text(json_object_array_get_idx(content,i),"text");
        if (strncmp(s,open,strlen(open)) || !strstr(s,"</send_user_message_question_reply>")) continue;
        json_object *records=json_tokener_parse(s+strlen(open));
        if (json_object_is_type(records,json_type_array)) {
            for (size_t j=0;j<json_object_array_length(records);j++) {
                json_object *r=json_object_array_get_idx(records,j);
                if (*json_text(r,"answer") && *json_text(r,"questionItemId"))
                    json_object_object_add(e->elsewhere,json_text(r,"questionItemId"),json_object_new_boolean(1));
            }
        }
        json_object_put(records);
    }
}

static json_object *question_key(json_object *q,size_t index) {
    json_object *key=json_object_new_array();
    json_object_array_add(key,json_object_new_string("request_user_input_async"));
    json_object_array_add(key,json_object_get(get(q,"id")));
    json_object_array_add(key,json_object_new_int((int)index));
    return key;
}

static void advance_question(struct exchange *e) {
    json_object *q=json_object_array_get_idx(e->questions,0);
    if (!q) return;
    int async=json_object_get_boolean(get(q,"async"));
    size_t i=(size_t)json_object_get_int(get(q,"index"));
    json_object *list=get(q,"list"), *field=json_object_array_get_idx(list,i);
    if (async) {
        json_object *key=question_key(q,i);
        int resolved=get(e->elsewhere,json_object_to_json_string_ext(key,JSON_C_TO_STRING_PLAIN))!=NULL;
        json_object_put(key);
        if (resolved) {
            if (e->question_due) e->callbacks->dismiss(e->context);
            e->question_due=0;
            if (++i>=json_object_array_length(list)) drop_question(e,0);
            else json_object_object_add(q,"index",json_object_new_int((int)i));
            return;
        }
    }
    const char *title=json_text(field,async?"title":"question");
    json_object *options=get(field,"options");
    size_t count=json_object_is_type(options,json_type_array)?json_object_array_length(options):0;
    if (!e->question_due) {
        char prompt[4096];
        size_t used=snprintf(prompt,sizeof(prompt),"提问（%zu/%zu，90 秒内回复）\n%s",i+1,json_object_array_length(list),title);
        for (size_t k=0;k<count && used<sizeof(prompt);k++) {
            json_object *opt=json_object_array_get_idx(options,k);
            used+=snprintf(prompt+used,sizeof(prompt)-used,"\n%zu. %s",k+1,
                async ? json_object_get_string(opt) : json_text(opt,"label"));
        }
        if (used<sizeof(prompt) && e->callbacks->prompt(e->context,prompt)) {
            e->question_due=qq_monotime()+90000;
            return;
        }
    }
    char *response=e->callbacks->answer(e->context);
    if (!response && qq_monotime()<e->question_due) return;
    e->callbacks->dismiss(e->context);
    e->question_due=0;
    if (response) {
        char *end=NULL;
        long option=strtol(response,&end,10);
        const char *text=response;
        if (end!=response && !*end && option>0 && (size_t)option<=count) {
            json_object *opt=json_object_array_get_idx(options,(size_t)option-1);
            text=async ? json_object_get_string(opt) : json_text(opt,"label");
        }
        if (async) {
            json_object *key=question_key(q,i), *receipt=json_object_new_object();
            json_object_object_add(receipt,"questionItemId",json_object_new_string(json_object_to_json_string_ext(key,JSON_C_TO_STRING_PLAIN)));
            json_object_put(key);
            json_object_object_add(receipt,"question",json_object_new_string(title));
            json_object_object_add(receipt,"answer",json_object_new_string(text));
            json_object_array_add(e->receipts,receipt);
        } else {
            json_object *result=json_object_new_object(), *answers=json_object_new_array();
            json_object_array_add(answers,json_object_new_string(text));
            json_object_object_add(result,"answers",answers);
            json_object_object_add(get(q,"answers"),json_text(field,"id"),result);
        }
        free(response);
    }
    if (++i<json_object_array_length(list)) {
        json_object_object_add(q,"index",json_object_new_int((int)i));
        return;
    }
    if (!async && !e->finished) {
        json_object *packet=json_object_new_object(),*result=json_object_new_object();
        json_object_object_add(result,"answers",json_object_get(get(q,"answers")));
        json_object_object_add(packet,"result",result);
        json_object_object_add(packet,"id",json_object_get(get(q,"id")));
        qq_wire_send(&e->wire,packet);
        json_object_put(packet);
    }
    drop_question(e,0);
}

/* Escape '<' inside user answers so it cannot terminate the reply envelope. */
static json_object *receipt_input(json_object *receipts) {
    const char *raw=json_object_to_json_string_ext(receipts,JSON_C_TO_STRING_PLAIN);
    size_t n=strlen(raw);
    if (n>99000) return NULL;
    char *msg=malloc(6*n+90);
    if (!msg) return NULL;
    char *p=stpcpy(msg,"<send_user_message_question_reply>\n");
    for (;*raw;raw++) { if (*raw=='<') p=stpcpy(p,"\\u003c"); else *p++=*raw; }
    strcpy(p,"\n</send_user_message_question_reply>");
    json_object *input=json_object_new_array(), *part=json_object_new_object();
    json_object_object_add(part,"type",json_object_new_string("text"));
    json_object_object_add(part,"text",json_object_new_string(msg));
    json_object_object_add(part,"text_elements",json_object_new_array());
    json_object_array_add(input,part);
    free(msg);
    return input;
}
