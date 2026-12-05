"""Exercise the production SQLite engine, SD VFS and repositories on the host.

Process death and injected syscall failures do not replace real SD power tests.
"""
from pathlib import Path
import tempfile
from host_support import prepare, compile_sqlite_run

with tempfile.TemporaryDirectory(prefix="nomadcast-sqlite-") as directory:
    work = Path(directory)
    prepare(work)
    compile_sqlite_run(work, "store_test", r'''
#include <assert.h>
#include "app.h"
#include "podcast_store.h"
#include "play_history.h"
#include "playback_store.h"
#include "task_store.h"
#include "mp4_remux.h"
#include "storage_paths.h"
/* Inject failures at the real VFS syscall boundary. */
static bool fail_write, fail_sync, model_locked;
void podcast_model_download_lock(struct PodcastApp *app){(void)app;assert(!model_locked);model_locked=true;}
void podcast_model_download_unlock(struct PodcastApp *app){(void)app;assert(model_locked);model_locked=false;}
static int checked_write(int fd,const void *p,unsigned n) {
    assert(!model_locked);if(fail_write){errno=ENOSPC;return -1;}return write(fd,p,n);
}
static int checked_sync(int fd) {
    assert(!model_locked);if(fail_sync){errno=EIO;return -1;}return _commit(fd);
}
#define write checked_write
#define _commit checked_sync
#include "sd_sqlite_vfs.c"
#undef write
#undef _commit
static int scalar(sqlite3 *db,const char *sql) {
    sqlite3_stmt *s=NULL;assert(sqlite3_prepare_v2(db,sql,-1,&s,NULL)==SQLITE_OK);
    assert(sqlite3_step(s)==SQLITE_ROW);int n=sqlite3_column_int(s,0);sqlite3_finalize(s);return n;
}
static int verify(sqlite3 *db,void *unused) {
    (void)unused;
    assert(scalar(db,"SELECT sum(n) FROM job_counts")==scalar(db,"SELECT count(*) FROM jobs"));
    assert(scalar(db,"SELECT count(*) FROM channels c WHERE local_count<>(SELECT count(*) FROM assets a WHERE a.channel_id=c.id AND a.epoch=c.epoch AND a.available=1)")==0);
    assert(scalar(db,"SELECT recent_count FROM statistics")==scalar(db,"SELECT count(*) FROM audio_resume"));
    sqlite3_stmt *s=NULL;assert(sqlite3_prepare_v2(db,"PRAGMA quick_check",-1,&s,NULL)==SQLITE_OK);
    assert(sqlite3_step(s)==SQLITE_ROW);assert(!strcmp((const char *)sqlite3_column_text(s,0),"ok"));sqlite3_finalize(s);
    return SQLITE_OK;
}
static int bulk_seed(sqlite3 *db,void *unused) {
    (void)unused;assert(media_db_begin(db)==SQLITE_OK);
    /* 100 channels x 1000 assets: realistic long-lived catalog, no RAM list. */
    sqlite3_stmt *e=NULL,*a=NULL,*r=NULL;
    assert(sqlite3_prepare_v2(db,"INSERT INTO episodes(id,channel_id,title,duration) VALUES(?,?,?,?)",-1,&e,NULL)==SQLITE_OK);
    assert(sqlite3_prepare_v2(db,"INSERT INTO assets(episode_id,channel_id,epoch,version,path,available,downloaded_seq,pub_sort,duration) VALUES(?,?,0,1,?,1,?,?,?)",-1,&a,NULL)==SQLITE_OK);
    assert(sqlite3_prepare_v2(db,"INSERT INTO audio_resume(path,resume_byte,resume_sec,updated_seq,updated_wall) VALUES(?,0,0,?,0)",-1,&r,NULL)==SQLITE_OK);
    for(int c=100;c<200;c++) {
        char sql[256];snprintf(sql,sizeof(sql),"INSERT INTO channels(id,provider_id,title) VALUES('apple-%d','%d','bulk')",c,c);
        assert(media_db_exec(db,sql)==SQLITE_OK);
        podcast_key_t channel=podcast_key_apple(c);
        for(int i=0;i<1000;i++) {
            char guid[32],path[256];snprintf(guid,sizeof(guid),"bulk-%d",i);
            podcast_key_t key=podcast_key_episode(channel,guid,NULL);
            snprintf(path,sizeof(path),PODCAST_AUDIO_DIR "/bulk-%d-%d.aac",c,i);
            sqlite3_bind_text(e,1,key.text,-1,SQLITE_TRANSIENT);sqlite3_bind_text(e,2,channel.text,-1,SQLITE_TRANSIENT);
            sqlite3_bind_text(e,3,guid,-1,SQLITE_TRANSIENT);sqlite3_bind_int(e,4,i%17);
            assert(sqlite3_step(e)==SQLITE_DONE);sqlite3_reset(e);
            sqlite3_bind_text(a,1,key.text,-1,SQLITE_TRANSIENT);sqlite3_bind_text(a,2,channel.text,-1,SQLITE_TRANSIENT);
            sqlite3_bind_text(a,3,path,-1,SQLITE_TRANSIENT);sqlite3_bind_int(a,4,i);sqlite3_bind_int(a,5,i%13);sqlite3_bind_int(a,6,i%17);
            assert(sqlite3_step(a)==SQLITE_DONE);sqlite3_reset(a);
            sqlite3_bind_text(r,1,path,-1,SQLITE_TRANSIENT);sqlite3_bind_int(r,2,1000+(c-100)*1000+i);
            assert(sqlite3_step(r)==SQLITE_DONE);sqlite3_reset(r);
        }
    }
    for(int i=0;i<600;i++) assert(media_db_exec(db,
        "INSERT INTO jobs(episode_id,channel_id,epoch,status,created,path,audio_url) SELECT id,channel_id,0,3,0,'','' FROM episodes LIMIT 1")==SQLITE_OK);
    sqlite3_finalize(e);sqlite3_finalize(a);sqlite3_finalize(r);
    return media_db_end(db,SQLITE_OK);
}
static void commit_audio(DownloadTask *t) {
    char dir[512];snprintf(dir,sizeof(dir),"%s",t->file_path);*strrchr(dir,'/')=0;
    assert(podcast_storage_prepare_dir(dir));assert(mp4_copy_file("source.media",t->file_path,NULL,NULL));
    t->status=DOWNLOAD_STATUS_COMPLETED;t->progress=100;assert(podcast_store_job_update(t));
}
int main(void) {
    assert(podcast_store_init());
    Channel *channel=calloc(1,sizeof(*channel));Episode *episode=calloc(1,sizeof(*episode));
    DownloadTask *t=calloc(1,sizeof(*t)),*saved=calloc(1,sizeof(*saved));assert(channel&&episode&&t&&saved);
    channel->id=podcast_key_apple(UINT64_MAX);channel->collection_id=UINT64_MAX;
    strcpy(channel->title,"rich channel");strcpy(channel->artist,"artist survives task admission");
    assert(podcast_store_channels(channel,1));
    episode->id=podcast_key_episode(channel->id,"guid",NULL);episode->channel_id=channel->id;
    strcpy(episode->title,"episode title");assert(podcast_store_episodes(episode,1));
    t->episode_id=episode->id;t->channel_id=channel->id;t->collection_id=UINT64_MAX;
    strcpy(t->audio_url,"https://audio");strcpy(t->channel_title,"minimal");strcpy(t->episode_title,"episode title");
    assert(podcast_store_job_create(t)==1);assert(podcast_store_job_create(t)<0); /* duplicate active */
    assert(podcast_store_channel(channel->id,false,channel));assert(channel->collection_id==UINT64_MAX);
    assert(!strcmp(channel->artist,"artist survives task admission"));
    FILE *f=fopen("source.media","wb");assert(f);fputs("audio fixture",f);fclose(f);
    assert(podcast_store_library_count()==0);t->status=DOWNLOAD_STATUS_COMPLETED;
    assert(!podcast_store_job_update(t)); /* bytes without commit proof are not published */
    commit_audio(t);assert(podcast_store_library_count()==1);
    assert(podcast_store_job_update(t));assert(podcast_store_library_count()==1);
    assert(podcast_store_remove_episode(t->episode_id));assert(podcast_store_library_count()==0);
    assert(podcast_store_job_update(t));assert(podcast_store_library_count()==0); /* no resurrection */
    assert(podcast_store_job_create(t)==2);commit_audio(t);assert(podcast_store_library_count()==1);
    assert(podcast_store_remove_channel(t->channel_id));assert(podcast_store_library_count()==0);
    assert(podcast_store_job_update(t));assert(podcast_store_library_count()==0); /* epoch fence */
    assert(podcast_store_job_create(t)==3);commit_audio(t);assert(podcast_store_library_count()==1);
    play_history_upsert(t->file_path,123,12);play_history_entry_t entry;
    assert(play_history_find(t->file_path,&entry)&&entry.resume_byte==123&&!strcmp(entry.title,"episode title"));
    assert(playback_set_position(episode->id,episode->channel_id,12,60));
    fail_write=true;assert(!playback_set_position(episode->id,episode->channel_id,22,60));fail_write=false;
    assert(playback_save());assert(playback_get_position(episode->id)==22);
    fail_sync=true;assert(!playback_set_position(episode->id,episode->channel_id,32,60));fail_sync=false;
    assert(playback_save());assert(playback_get_position(episode->id)==32);
    assert(playback_mark_completed(episode->id,episode->channel_id,true));assert(playback_is_completed(episode->id));
    assert(playback_get_position(episode->id)==32); /* done flag preserves position */
    play_history_tick(t->file_path,true,0);play_history_tick(t->file_path,true,15000);
    assert(play_history_total_ms()==15000);play_history_save();assert(play_history_total_ms()==15000);
    play_history_tick(t->file_path,false,20000);assert(play_history_total_ms()==20000);
    play_history_tick(t->file_path,false,80000);assert(play_history_total_ms()==20000);
    play_history_tick(t->file_path,true,80000);play_history_session_end(85000);assert(play_history_total_ms()==25000);
    /* A cancelled job cannot publish after deletion. */
    t->episode_id=podcast_key_episode(channel->id,"cancelled",NULL);assert(podcast_store_job_create(t)==4);
    assert(podcast_store_job_delete(t->id));assert(!podcast_store_job_update(t));
    assert(podcast_store_cleanup(8));
    PodcastModel model={.task_store_mutex=(void *)1};PodcastApp app={.model=&model};
    for(int i=0;i<32;i++) {
        char guid[32];snprintf(guid,sizeof(guid),"active-%d",i);
        assert(task_store_create(&app,"episode","channel",60,NULL,"https://audio",podcast_key_episode(channel->id,guid,NULL),channel->id,UINT64_MAX,"")>0);
    }
    assert(model.download_task_count==32&&model.download_task_capacity==32);
    assert(task_store_create(&app,"overflow","channel",60,NULL,"https://audio",podcast_key_episode(channel->id,"overflow",NULL),channel->id,UINT64_MAX,"")<0);
    model.download_tasks[0].status=DOWNLOAD_STATUS_DOWNLOADING;
    assert(task_store_update(&app,model.download_tasks[0].id));
    assert(task_store_load(&app)==32&&model.download_tasks[0].status==DOWNLOAD_STATUS_PENDING);
    while(model.download_task_count) assert(task_store_delete(&app,model.download_tasks[0].id));
    free(model.download_tasks);
    assert(media_db_run(bulk_seed,NULL)==SQLITE_OK);
    assert(podcast_store_library_count()==100001);assert(play_history_count()==100001);
    Episode *first=calloc(20,sizeof(*first)),*next=calloc(20,sizeof(*next)),*back=calloc(20,sizeof(*back));assert(first&&next&&back);
    for(int sort=0;sort<6;sort++) {
        int n=0,total=0;podcast_key_t key=podcast_key_apple(100);
        assert(podcast_store_local_page(key,sort,NULL,false,first,&n,&total)&&n==20&&total==1000);
        podcast_store_cursor_t cursor={first[19].storage_order,first[19].id,true};
        assert(podcast_store_local_page(key,sort,&cursor,false,next,&n,&total)&&n==20);
        for(int i=0;i<20;i++)for(int j=0;j<20;j++)assert(!podcast_key_equal(first[i].id,next[j].id));
        cursor=(podcast_store_cursor_t){next[0].storage_order,next[0].id,true};
        assert(podcast_store_local_page(key,sort,&cursor,true,back,&n,&total)&&n==20);
        for(int i=0;i<20;i++)assert(podcast_key_equal(first[i].id,back[i].id));
    }
    play_history_entry_t *rows=calloc(20,sizeof(*rows));int n=0,total=0;
    assert(play_history_cursor_page(0,false,rows,&n,&total)&&n==20&&total==100001);
    int64_t first_order=rows[0].order,last_order=rows[19].order;
    assert(play_history_cursor_page(last_order,false,rows,&n,&total)&&n==20&&rows[0].order<last_order);
    assert(play_history_cursor_page(rows[0].order,true,rows,&n,&total)&&n==20&&rows[0].order==first_order);
    assert(podcast_store_remove_channel(podcast_key_apple(100)));assert(podcast_store_library_count()==99001);
    assert(podcast_store_cleanup(2)); /* bounded GC does not re-expose the channel */
    assert(podcast_store_library_count()==99001);
    DownloadTask *jobs=calloc(20,sizeof(*jobs));podcast_job_counts_t totals;
    assert(podcast_store_job_page(0,false,jobs,&n,&totals)&&n==20&&totals.failed==600);
    int first_id=jobs[0].id,last_id=jobs[19].id;
    assert(podcast_store_job_page(last_id,false,jobs,&n,&totals)&&n==20&&jobs[0].id<last_id);
    assert(podcast_store_job_page(jobs[0].id,true,jobs,&n,&totals)&&n==20&&jobs[0].id==first_id);free(jobs);
    assert(media_db_run(verify,NULL)==SQLITE_OK);
    assert(media_db_suspend());assert(!podcast_store_job_get(3,saved));media_db_resume();
    assert(podcast_store_job_get(3,saved));assert(play_history_total_ms()==25000);
    assert(media_db_run(verify,NULL)==SQLITE_OK);
    char long_uri[2000];memset(long_uri,'x',sizeof(long_uri)-1);long_uri[sizeof(long_uri)-1]=0;
    play_history_reset();play_history_tick(long_uri,true,100000);
    play_history_tick(long_uri,true,115000);play_history_session_end(120000);
    assert(play_history_total_ms()==45000); /* long URLs cannot split a session on each tick */
    free(first);free(next);free(back);free(rows);free(t);free(saved);free(channel);free(episode);
    puts("SQLite passed: 100 channels / 100000 assets and history, six keyset sorts, fsync/ENOSPC, fences, monotonic time, reopen");
}
''', ["play_history.c", "playback_store.c", "task_store.c"], vfs=False)

