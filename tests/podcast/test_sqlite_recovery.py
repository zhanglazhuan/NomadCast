"""Real rollback-journal recovery after a host process exits without cleanup."""
from pathlib import Path
import hashlib
import subprocess
import tempfile
from host_support import prepare, compile_sqlite_run

with tempfile.TemporaryDirectory(prefix="nomadcast-sqlite-crash-") as directory:
    work = Path(directory)
    prepare(work)
    compile_sqlite_run(work, "recovery", r'''
#include <assert.h>
#include "podcast_store.h"
static int initialize(sqlite3 *db,void *unused) {
    (void)unused;
    return media_db_exec(db,"CREATE TABLE probe(id INTEGER PRIMARY KEY,payload TEXT);INSERT INTO probe VALUES(1,'committed');");
}
static int crash(sqlite3 *db,void *unused) {
    (void)unused;assert(media_db_begin(db)==SQLITE_OK);
    sqlite3_stmt *s=NULL;
    assert(sqlite3_prepare_v2(db,"INSERT INTO probe(payload) VALUES(?)",-1,&s,NULL)==SQLITE_OK);
    char payload[4096];memset(payload,'x',sizeof(payload));
    for(int i=0;i<2000;i++) {
        sqlite3_bind_text(s,1,payload,sizeof(payload),SQLITE_STATIC);
        assert(sqlite3_step(s)==SQLITE_DONE);sqlite3_reset(s);
    }
    /* Many dirty pages have spilled to the main DB with a hot rollback journal. */
    _exit(77);
}
static int verify(sqlite3 *db,void *unused) {
    (void)unused;sqlite3_stmt *s=NULL;
    assert(sqlite3_prepare_v2(db,"SELECT count(*) FROM probe",-1,&s,NULL)==SQLITE_OK);
    assert(sqlite3_step(s)==SQLITE_ROW&&sqlite3_column_int(s,0)==1);sqlite3_finalize(s);
    assert(sqlite3_prepare_v2(db,"PRAGMA quick_check",-1,&s,NULL)==SQLITE_OK);
    assert(sqlite3_step(s)==SQLITE_ROW&&!strcmp((const char *)sqlite3_column_text(s,0),"ok"));sqlite3_finalize(s);
    return SQLITE_OK;
}
static int mismatch(sqlite3 *db,void *unused) {(void)unused;return media_db_exec(db,"PRAGMA user_version=999");}
int main(int argc,char **argv) {
    if(argc==1) {assert(podcast_store_init());assert(media_db_run(initialize,NULL)==SQLITE_OK);}
    else if(!strcmp(argv[1],"invalid")) {assert(!podcast_store_init());return 0;}
    else {
        assert(podcast_store_init());
        if(!strcmp(argv[1],"crash"))media_db_run(crash,NULL);
        else if(!strcmp(argv[1],"mismatch"))assert(media_db_run(mismatch,NULL)==SQLITE_OK);
        else assert(media_db_run(verify,NULL)==SQLITE_OK);
    }
    assert(media_db_suspend());return 0;
}
''')
    exe = work / "recovery.exe"
    result = subprocess.run([str(exe), "crash"], cwd=work)
    assert result.returncode == 77
    journal = work / "data/catalog.sqlite-journal"
    assert journal.stat().st_size > 512
    assert (work / "data/catalog.sqlite").stat().st_size > 128 * 1024
    subprocess.run([str(exe), "verify"], cwd=work, check=True)
    subprocess.run([str(exe), "mismatch"], cwd=work, check=True)
    database = work / "data/catalog.sqlite"
    before = hashlib.sha256(database.read_bytes()).digest()
    subprocess.run([str(exe), "invalid"], cwd=work, check=True)
    assert before == hashlib.sha256(database.read_bytes()).digest()
    for payload in (b"broken database, do not overwrite", b""):
        database.write_bytes(payload)
        subprocess.run([str(exe), "invalid"], cwd=work, check=True)
        assert database.read_bytes() == payload
    print("SQLite recovery passed: hot journal, uncommitted page spill, quick_check, incompatible/corrupt/empty DB preserved")
