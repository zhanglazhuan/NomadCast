"""Compile production podcast C modules against small host HAL shims."""
from pathlib import Path
import os
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]
IDF = Path(os.environ.get("IDF_PATH", "C:/Espressif/frameworks/esp-idf-v5.5.3"))
CJSON = IDF / "components/json/cJSON"
MBEDTLS = IDF / "components/mbedtls/mbedtls"
CC = shutil.which("gcc")


def prepare(work):
    if not CC or not (CJSON / "cJSON.c").exists():
        raise RuntimeError("gcc and ESP-IDF sources are required")
    (work / "freertos").mkdir(exist_ok=True)
    (work / "host.h").write_text(r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define mkdir(path, mode) _mkdir(path)
#define fsync _commit
#endif
""")
    (work / "freertos/FreeRTOS.h").write_text("#pragma once\n#define portMAX_DELAY 0\n")
    (work / "freertos/semphr.h").write_text(r"""
#pragma once
typedef void *SemaphoreHandle_t;
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
static inline void *xSemaphoreCreateMutex(void) { return (void *)1; }
static inline int xSemaphoreTake(void *s, unsigned t) { (void)s; (void)t; return 1; }
static inline void xSemaphoreGive(void *s) { (void)s; }
static inline void vSemaphoreDelete(void *s) { (void)s; }
""")
    (work / "wifi_hal.h").write_text("#pragma once\n")
    (work / "esp_log.h").write_text("#define ESP_LOGE(tag, ...) ((void)(tag))\n#define ESP_LOGW(tag, ...) ((void)(tag))\n#define ESP_LOGI(tag, ...) ((void)(tag))\n")
    (work / "esp_mac.h").write_text("#include <stdint.h>\n#define ESP_MAC_WIFI_STA 0\nstatic inline int esp_read_mac(uint8_t *m,int t){(void)t;memset(m,1,6);return 0;}\n")
    (work / "flash_store.h").write_text(r"""
#pragma once
static inline int flash_get_i32(const char *n,const char *k,int d){(void)n;(void)k;return d;}
static inline int flash_get_str(const char *n,const char *k,char *v,size_t z,const char *d){(void)n;(void)k;snprintf(v,z,"%s",d);return 0;}
static inline int flash_set_i32(const char *n,const char *k,int v){(void)n;(void)k;(void)v;return 0;}
static inline int flash_set_str(const char *n,const char *k,const char *v){(void)n;(void)k;(void)v;return 0;}
""")
    (work / "server_config.h").write_text('#define NOMADCAST_SERVER_BASE "http://unit.test/podcast"\n')
    (work / "test_mbedtls_config.h").write_text("#define MBEDTLS_SHA256_C\n#define MBEDTLS_PLATFORM_C\n")
    (work / "app.h").write_text('#pragma once\n#include "model.h"\ntypedef struct PodcastApp { PodcastModel *model; } PodcastApp;\n')
    for path in (ROOT / "apps/podcast").glob("*.h"):
        if path.name != "app.h":
            shutil.copyfile(path, work / path.name)
    for path in (ROOT / "apps/podcast").glob("*.c"):
        shutil.copyfile(path, work / path.name)

    for folder,pattern in [("system/sqlite","*.h"),("system/media_db","*.[ch]"),("system/audio_player","play_history.[ch]")]:
        for path in (ROOT/folder).glob(pattern):
            shutil.copyfile(path,work/path.name)
    shutil.copyfile(ROOT/"system/sqlite/sd_sqlite_vfs.c",work/"sd_sqlite_vfs.c")


def compile_run(work, name, source, modules, defines=()):
    (work / f"{name}.c").write_text(source, encoding="utf-8")
    exe = work / (name + (".exe" if os.name == "nt" else ""))
    args = [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-ffunction-sections", "-fdata-sections",
            "-include", str(work / "host.h"), "-I", str(work), "-I", str(CJSON),
            "-I", str(MBEDTLS / "include"), '-DMBEDTLS_CONFIG_FILE="test_mbedtls_config.h"',
            '-DPODCAST_STORAGE_ROOT="data"', "-Wl,--gc-sections", str(work / f"{name}.c")]
    args += list(defines)
    args += [str(work / module) for module in modules]
    args += [str(CJSON / "cJSON.c"), str(MBEDTLS / "library/sha256.c"),
             str(MBEDTLS / "library/platform_util.c"), str(MBEDTLS / "library/platform.c"), "-o", str(exe), "-lm"]
    subprocess.run(args, check=True)
    subprocess.run([str(exe)], cwd=work, check=True)

SQLITE_FLAGS = ['-DMEDIA_DB_ROOT="data"','-DSQLITE_OS_OTHER=1','-DSQLITE_THREADSAFE=0','-DSQLITE_OMIT_LOAD_EXTENSION','-DSQLITE_DEFAULT_CACHE_SIZE=-128']
_SQLITE_TEMP = None

def compile_sqlite_run(work,name,source,modules=(),defines=(),vfs=True):
    global _SQLITE_TEMP
    import tempfile
    if _SQLITE_TEMP is None:
        _SQLITE_TEMP=tempfile.TemporaryDirectory(prefix="nomadcast-sqlite-object-")
        obj=Path(_SQLITE_TEMP.name)/"sqlite3.o"
        subprocess.run([CC,"-std=c11","-O1","-w",*SQLITE_FLAGS,"-c",str(ROOT/"system/sqlite/sqlite3.c"),"-o",str(obj)],check=True)
    obj=str(Path(_SQLITE_TEMP.name)/"sqlite3.o")
    production=["identity.c","storage_paths.c","podcast_store.c","mp4_remux.c","media_db.c",obj]
    if vfs: production.append("sd_sqlite_vfs.c")
    compile_run(work,name,source,[*production,*modules],[*SQLITE_FLAGS,*defines])
