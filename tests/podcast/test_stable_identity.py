"""Stable identity / new-format persistence regression (production C modules)."""
from pathlib import Path
import tempfile
from host_support import prepare, compile_run, compile_sqlite_run

with tempfile.TemporaryDirectory(prefix="nomadcast-identity-") as directory:
    work = Path(directory)
    prepare(work)
    compile_sqlite_run(work, "identity_test", r'''
#include <assert.h>
#include <inttypes.h>
#include "identity.h"
#include "model.h"
#include "app.h"
#include "cache.h"
#include "podcast_store.h"
#include "mp4_remux.h"

int main(void)
{
    podcast_key_t apple = podcast_key_apple(UINT64_MAX);
    assert(!strcmp(apple.text, "apple-18446744073709551615"));
    assert(podcast_key_equal(apple, podcast_key_parse(apple.text)));
    assert(!podcast_key_valid(podcast_key_parse("apple-18446744073709551616")));
    assert(!podcast_key_valid(podcast_key_parse("apple-01")));
    cJSON *j = cJSON_Parse("{\"id\":\"18446744073709551615\"}");
    assert(podcast_json_u64(j,"id")==UINT64_MAX); cJSON_Delete(j);
    j=cJSON_Parse("{\"id\":9007199254740992}"); assert(podcast_json_u64(j,"id")==0); cJSON_Delete(j);

    podcast_key_t channel=podcast_key_apple(1000), other=podcast_key_apple(1001);
    podcast_key_t first=podcast_key_episode(channel,"opaque-guid", "https://cdn/a");
    assert(podcast_key_equal(first,podcast_key_episode(channel,"opaque-guid", "https://cdn/b")));
    assert(!podcast_key_equal(first,podcast_key_episode(other,"opaque-guid", "https://cdn/a")));
    assert(!podcast_key_equal(first,podcast_key_episode(channel,"OPAQUE-GUID", "https://cdn/a")));
    char long_guid[4096]; memset(long_guid,'x',sizeof(long_guid)); long_guid[4095]=0;
    podcast_key_t long_key=podcast_key_episode(channel,long_guid,NULL);long_guid[4000]='y';
    assert(!podcast_key_equal(long_key,podcast_key_episode(channel,long_guid,NULL)));
    char source[256];
    assert(podcast_identity_source_url("http://unit.test/podcast/api/raw?url=https://cdn/a%3Fx%3D1%26y%3D2",source,sizeof(source)));
    assert(!strcmp(source,"https://cdn/a?x=1&y=2"));
    assert(!podcast_identity_source_url("http://unit.test/podcast/api/raw?url=%00",source,sizeof(source)));


    assert(podcast_store_init());
    PodcastApp app={0}; podcast_model_init(&app); assert(app.model);
    Channel *charts=calloc(1200,sizeof(*charts));assert(charts);
    for(int i=0;i<1200;i++){charts[i].id=podcast_key_apple((uint64_t)i+1);charts[i].collection_id=(uint64_t)i+1;}
    podcast_model_import_channels(&app,charts,1200);
    Channel *search=calloc(1,sizeof(*search));assert(search);search->id=other;search->collection_id=1001;
    podcast_model_set_search_results(&app,search,1,NULL,0,"query");
    assert(podcast_model_get_channel_by_id(&app,channel)->collection_id==1000);
    assert(podcast_model_get_channel_by_id(&app,other)->collection_id==1001);
    podcast_model_set_current_channel(&app,search,NULL,0);
    podcast_model_clear_search_results(&app);
    assert(podcast_model_get_current_channel(&app)->collection_id==1001);
    Episode *episodes=calloc(2,sizeof(*episodes));assert(episodes);
    episodes[0].id=first;episodes[0].channel_id=channel;
    episodes[1].id=podcast_key_episode(other,"next",NULL);episodes[1].channel_id=other;
    assert(podcast_store_episodes(episodes,2));
    app.model->local_sd_mounted=true;
    podcast_key_t queue[]={first,episodes[1].id};
    podcast_model_set_queue(&app,queue,2);
    assert(podcast_key_equal(podcast_model_queue_current(&app),first));
    assert(podcast_key_equal(podcast_model_queue_next(&app),queue[1]));
    assert(!podcast_key_valid(podcast_model_queue_next(&app)));
    assert(media_db_suspend());media_db_resume();
    podcast_key_t *saved=NULL;int count=0,index=0;
    assert(podcast_store_queue_load(&saved,&count,&index));
    assert(count==2&&index==1&&podcast_key_equal(saved[1],queue[1]));free(saved);free(episodes);
    assert(media_db_suspend());app.model->local_sd_mounted=false;
    assert(podcast_model_set_queue(&app,queue,2));assert(!app.model->queue_persistent);
    assert(podcast_key_equal(podcast_model_queue_next(&app),queue[1]));
    media_db_resume();saved=NULL;
    assert(podcast_store_queue_load(&saved,&count,&index)&&index==1);free(saved);
    podcast_model_deinit(&app);
    puts("Stable Apple/GUID identity, 1200 chart channels, search ownership and durable queue passed");
}
''', ["model.c"])

    compile_run(work, "search_test", r'''
#include <assert.h>
#include "backend.h"
static int http_calls;
char *http_get_sync(const char *url,int *status,int *length)
{
    (void)url;
    ++http_calls;
    const char *body="{\"results\":[{\"collectionId\":\"18446744073709551615\",\"collectionName\":\"first\",\"feedUrl\":\"https://feed/a\"},{\"collectionId\":1000,\"collectionName\":\"second\",\"feedUrl\":\"https://feed/b\"}]}";
    cJSON *root=cJSON_Parse(body);assert(root);
    char description[8000];memset(description,'x',sizeof(description)-1);description[sizeof(description)-1]=0;
    cJSON *results=cJSON_GetObjectItem(root,"results");
    assert(cJSON_AddStringToObject(cJSON_GetArrayItem(results,0),"description",description));
    char *copy=cJSON_PrintUnformatted(root);cJSON_Delete(root);assert(copy);
    *status=200;*length=(int)strlen(copy);return copy;
}
void http_free_response_body(void *body){free(body);}
void http_client_init(void){}
void http_client_deinit(void){}
int main(void)
{
    bk_channel_t *channels=NULL;
    assert(backend_search_podcasts_sync(&channels,"query","cn",20)==2);
    assert(channels[0].collection_id==UINT64_MAX);assert(channels[1].collection_id==1000);
    assert(!strcmp(channels[0].title,"first"));assert(!strcmp(channels[1].title,"second"));
    assert(!strcmp(channels[1].feed_url,"https://feed/b"));free(channels);
    uint64_t ids[]={UINT64_MAX,1000};
    assert(backend_lookup_batch_sync(ids,2,"cn",&channels)==2);free(channels);
    int calls=http_calls;
    assert(backend_lookup_batch_sync(ids,2,"cn",&channels)==2);
    assert(http_calls==calls);assert(channels[0].collection_id==UINT64_MAX);
    assert(!strcmp(channels[1].feed_url,"https://feed/b"));free(channels);
    puts("Search/lookup passed: exact Apple IDs, long cached JSON, cache hit without network");
}
''', ["identity.c", "backend.c", "cache.c"])

    (work / "lvgl.h").write_text(r"""
#pragma once
#define LV_EVENT_DELETE 1
typedef struct lv_event_t { void *user_data; } lv_event_t;
typedef struct lv_obj_t {
    void *user_data;
    void (*cleanup)(lv_event_t *);
    void *event_data;
    bool fail_callback;
} lv_obj_t;
static inline void *lv_event_get_user_data(lv_event_t *event){return event->user_data;}
static inline void *lv_obj_get_user_data(lv_obj_t *object){return object->user_data;}
static inline void lv_obj_set_user_data(lv_obj_t *object,void *value){object->user_data=value;}
static inline void *lv_obj_add_event_cb(lv_obj_t *object,void (*cb)(lv_event_t *),int code,void *data){
    (void)code;if(object->fail_callback)return NULL;object->cleanup=cb;object->event_data=data;return object;
}
""")
    compile_run(work, "ui_identity_test", r'''
#include <assert.h>
#include "host.h"
#include "ui_identity.h"
static int allocations;
static bool fail_allocation;
static void *key_alloc(size_t size){if(fail_allocation)return NULL;void *p=malloc(size);if(p)allocations++;return p;}
static void key_free(void *p){if(p)allocations--;free(p);}
#define malloc key_alloc
#define free key_free
#include "ui_identity.c"
#undef malloc
#undef free
int main(void){
    lv_obj_t first={0},second={0},failure={.fail_callback=true};
    podcast_key_t key=podcast_key_apple(1000);
    assert(podcast_ui_set_key(&first,key));
    key=podcast_key_apple(2000);assert(podcast_ui_set_key(&second,key));
    assert(podcast_key_equal(podcast_ui_get_key(&first),podcast_key_apple(1000)));
    assert(!podcast_ui_set_key(&first,key));
    assert(!podcast_ui_set_key(&failure,key)&&failure.user_data==NULL);
    fail_allocation=true;lv_obj_t oom={0};assert(!podcast_ui_set_key(&oom,key));
    assert(allocations==2);
    lv_event_t event={first.event_data};first.cleanup(&event);
    event.user_data=second.event_data;second.cleanup(&event);
    assert(allocations==0);puts("UI identity passed: owned copies, replacement rejection, OOM, deletion cleanup");
}
''', ["identity.c"])
