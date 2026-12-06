#import <Foundation/Foundation.h>
#include <os/lock.h>
#include <stdlib.h>
#include "sqlite3.h"
#define WINEMETAL_API
#include "../winemetal_thunks.h"

@interface CacheReader : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (dispatch_data_t)get:(NSData *)key;
@end

@interface CacheWriter : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (void)set:(NSData *)key value:(dispatch_data_t)value;
- (void)flushSync;
@end

@interface CacheReader () {
  sqlite3 *_db;
  sqlite3_stmt *_stmt;
  os_unfair_lock _lock;
}
@end

NSString *
dxmt_resolve_cache_dir(NSString *path, bool path_is_file) {
  if (![path hasPrefix:@"/"]) {
    char buf[PATH_MAX];
    size_t len = confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));

    if (!len) {
      return nil;
    }

    NSString *base = [NSString stringWithUTF8String:buf];
    path = [base stringByAppendingPathComponent:path];
  }
  [[NSFileManager defaultManager] createDirectoryAtPath:path_is_file ? [path stringByDeletingLastPathComponent] : path
                            withIntermediateDirectories:YES
                                             attributes:nil
                                                  error:nil];
  return path;
}

@implementation CacheReader

- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version {
  if ((self = [super init])) {
    _lock = OS_UNFAIR_LOCK_INIT;
    NSString *dbPath = dxmt_resolve_cache_dir(path, true);
    if (!dbPath) {
      NSLog(@"[CacheReader] Failed to resolve cache path");
      return nil;
    }
    NSString *tableName = [NSString stringWithFormat:@"cache_%llu", version];
    if (sqlite3_open_v2([dbPath fileSystemRepresentation], &_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) !=
        SQLITE_OK) {
      NSLog(@"[CacheReader] Failed to open DB: %s", sqlite3_errmsg(_db));
      sqlite3_close(_db);
      return nil;
    }

    sqlite3_busy_timeout(_db, 5000);
    sqlite3_exec(_db, "PRAGMA mmap_size=268435456;", NULL, NULL, NULL);

    NSString *sqlGet = [NSString stringWithFormat:@"SELECT value FROM %@ WHERE key = ?;", tableName];
    if (sqlite3_prepare_v2(_db, sqlGet.UTF8String, -1, &_stmt, NULL) != SQLITE_OK) {
      NSLog(@"[CacheReader] Failed to prepare SELECT: %s", sqlite3_errmsg(_db));
      sqlite3_close(_db);
      return nil;
    }
  }
  return self;
}

- (dispatch_data_t)get:(NSData *)key {
  os_unfair_lock_lock(&_lock);
  sqlite3_reset(_stmt);
  sqlite3_clear_bindings(_stmt);
  sqlite3_bind_blob64(_stmt, 1, key.bytes, key.length, SQLITE_STATIC);

  dispatch_data_t result = nil;
  if (sqlite3_step(_stmt) == SQLITE_ROW) {
    const void *bytes = sqlite3_column_blob(_stmt, 0);
    int len = sqlite3_column_bytes(_stmt, 0);
    result = dispatch_data_create(bytes, len, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  }
  sqlite3_reset(_stmt);
  os_unfair_lock_unlock(&_lock);
  return result;
}

- (void)dealloc {
  if (_stmt)
    sqlite3_finalize(_stmt);
  if (_db)
    sqlite3_close(_db);
  [super dealloc];
}

@end

static os_unfair_lock g_writers_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableArray<NSValue *> *g_live_writers = nil;
static bool g_atexit_registered = false;

static void
flush_all_cache_writers_atexit(void) {
  os_unfair_lock_lock(&g_writers_lock);
  NSMutableArray<CacheWriter *> *snapshot = nil;
  if (g_live_writers && g_live_writers.count > 0) {
    snapshot = [[NSMutableArray alloc] initWithCapacity:g_live_writers.count];
    for (NSValue *val in g_live_writers) {
      CacheWriter *writer = (CacheWriter *)[val pointerValue];
      if (writer) {
        [snapshot addObject:writer];
      }
    }
  }
  os_unfair_lock_unlock(&g_writers_lock);
  for (CacheWriter *writer in snapshot) {
    [writer flushSync];
  }
  [snapshot release];
}

static void
register_cache_writer(CacheWriter *writer) {
  os_unfair_lock_lock(&g_writers_lock);
  if (!g_live_writers) {
    g_live_writers = [[NSMutableArray alloc] init];
  }
  [g_live_writers addObject:[NSValue valueWithPointer:writer]];
  if (!g_atexit_registered) {
    g_atexit_registered = true;
    atexit(flush_all_cache_writers_atexit);
  }
  os_unfair_lock_unlock(&g_writers_lock);
}

static void
unregister_cache_writer(CacheWriter *writer) {
  os_unfair_lock_lock(&g_writers_lock);
  if (g_live_writers) {
    NSUInteger idx = [g_live_writers indexOfObject:[NSValue valueWithPointer:writer]];
    if (idx != NSNotFound) {
      [g_live_writers removeObjectAtIndex:idx];
    }
  }
  os_unfair_lock_unlock(&g_writers_lock);
}

typedef struct CachePendingEntry {
  NSData *key;
  dispatch_data_t value;
} CachePendingEntry;

@interface CacheWriter () {
  sqlite3 *_db;
  sqlite3_stmt *_stmt;
  os_unfair_lock _pending_lock;
  CachePendingEntry *_pending;
  size_t _pending_count;
  size_t _pending_cap;
  bool _flush_scheduled;
  dispatch_queue_t _flush_queue;
}
@end

@implementation CacheWriter

- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version {
  if ((self = [super init])) {
    _pending_lock = OS_UNFAIR_LOCK_INIT;
    _pending = NULL;
    _pending_count = 0;
    _pending_cap = 0;
    _flush_scheduled = false;
    NSString *dbPath = dxmt_resolve_cache_dir(path, true);
    if (!dbPath) {
      NSLog(@"[CacheWriter] Failed to resolve cache path");
      return nil;
    }

    NSString *lockPath = [dbPath stringByAppendingString:@"-lock"];
    int fd = open([lockPath fileSystemRepresentation], O_RDWR | O_CREAT, 0666);
    if (fd < 0) {
      NSLog(@"[CacheWriter] Failed to open file for locking %@", lockPath);
      return nil;
    }
    flock(fd, LOCK_EX);

    if (sqlite3_open_v2(
            [dbPath fileSystemRepresentation], &_db, //
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL
        ) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to open DB: %s", sqlite3_errmsg(_db));
      flock(fd, LOCK_UN);
      close(fd);
      return nil;
    }

    sqlite3_busy_timeout(_db, 5000);
    sqlite3_exec(_db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    sqlite3_exec(_db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);
    sqlite3_exec(_db, "PRAGMA temp_store=MEMORY;", NULL, NULL, NULL);

    NSString *tableName = [NSString stringWithFormat:@"cache_%llu", version];
    NSString *sqlCreate = [NSString stringWithFormat:@"CREATE TABLE IF NOT EXISTS %@ ("
                                                      "key BLOB PRIMARY KEY, "
                                                      "value BLOB NOT NULL);",
                                                     tableName];

    char *errMsg = NULL;
    if (sqlite3_exec(_db, sqlCreate.UTF8String, NULL, NULL, &errMsg) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to create table: %s", errMsg);
      sqlite3_free(errMsg);
    }

    flock(fd, LOCK_UN);
    close(fd);

    NSString *sqlSet = [NSString stringWithFormat:@"INSERT OR REPLACE INTO %@ (key, value) VALUES (?, ?);", tableName];
    if (sqlite3_prepare_v2(_db, sqlSet.UTF8String, -1, &_stmt, NULL) != SQLITE_OK) {
      NSLog(@"[CacheWriter] Failed to prepare INSERT: %s", sqlite3_errmsg(_db));
      sqlite3_close(_db);
      return nil;
    }

    dispatch_queue_attr_t attr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    _flush_queue = dispatch_queue_create("com.gmac.dxmt.cache_writer", attr);
    register_cache_writer(self);
  }
  return self;
}

- (void)drainPendingOnQueue {
  CachePendingEntry *entries = NULL;
  size_t count = 0;

  os_unfair_lock_lock(&_pending_lock);
  entries = _pending;
  count = _pending_count;
  _pending = NULL;
  _pending_count = 0;
  _pending_cap = 0;
  _flush_scheduled = false;
  os_unfair_lock_unlock(&_pending_lock);

  if (count == 0 || !entries) {
    free(entries);
    return;
  }

  bool in_tx = (sqlite3_exec(_db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) == SQLITE_OK);
  for (size_t i = 0; i < count; i++) {
    NSData *key = entries[i].key;
    dispatch_data_t value = entries[i].value;

    sqlite3_reset(_stmt);
    sqlite3_clear_bindings(_stmt);
    sqlite3_bind_blob64(_stmt, 1, key.bytes, key.length, SQLITE_STATIC);

    const void *bytes = NULL;
    size_t length = 0;
    dispatch_data_t flat = dispatch_data_create_map(value, &bytes, &length);
    sqlite3_bind_blob64(_stmt, 2, bytes, length, SQLITE_STATIC);

    if (sqlite3_step(_stmt) != SQLITE_DONE) {
      NSLog(@"[CacheWriter] Failed to insert: %s", sqlite3_errmsg(_db));
    }

    dispatch_release(flat);
    sqlite3_reset(_stmt);
    [key release];
    dispatch_release(value);
  }
  if (in_tx) {
    if (sqlite3_exec(_db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
      sqlite3_exec(_db, "ROLLBACK;", NULL, NULL, NULL);
    }
  }
  free(entries);
}

- (void)set:(NSData *)key value:(dispatch_data_t)value {
  if (!key || !value)
    return;
  NSData *keyCopy = [key copy];
  dispatch_retain(value);

  bool schedule_now = false;
  bool schedule_delayed = false;

  os_unfair_lock_lock(&_pending_lock);
  if (_pending_count == _pending_cap) {
    size_t next_cap = _pending_cap ? (_pending_cap * 2) : 64;
    CachePendingEntry *next = (CachePendingEntry *)realloc(_pending, next_cap * sizeof(CachePendingEntry));
    if (!next) {
      os_unfair_lock_unlock(&_pending_lock);
      [keyCopy release];
      dispatch_release(value);
      return;
    }
    _pending = next;
    _pending_cap = next_cap;
  }
  _pending[_pending_count].key = keyCopy;
  _pending[_pending_count].value = value;
  _pending_count++;

  if (_pending_count >= 32) {
    schedule_now = true;
    _flush_scheduled = true;
  } else if (!_flush_scheduled) {
    schedule_delayed = true;
    _flush_scheduled = true;
  }
  os_unfair_lock_unlock(&_pending_lock);

  if (schedule_now) {
    [self retain];
    dispatch_async(_flush_queue, ^{
      [self drainPendingOnQueue];
      [self release];
    });
  } else if (schedule_delayed) {
    [self retain];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), _flush_queue, ^{
      [self drainPendingOnQueue];
      [self release];
    });
  }
}

- (void)flushSync {
  if (!_flush_queue)
    return;
  dispatch_sync(_flush_queue, ^{
    [self drainPendingOnQueue];
  });
}

- (void)dealloc {
  unregister_cache_writer(self);
  [self flushSync];
  if (_flush_queue) {
    dispatch_release(_flush_queue);
    _flush_queue = NULL;
  }
  if (_stmt)
    sqlite3_finalize(_stmt);
  if (_db)
    sqlite3_close(_db);
  [super dealloc];
}

@end

int
_CacheReader_alloc_init(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  params->ret_cache = (obj_handle_t)[[CacheReader alloc] initWithPath:path version:params->version];
  [path release];
  return 0;
}

int
_CacheReader_get(void *obj) {
  struct unixcall_cache_get *params = obj;
  NSData *key =
      [[NSData alloc] initWithBytesNoCopy:(void *)params->key.ptr length:params->key_length freeWhenDone:false];
  CacheReader *reader = (CacheReader *)params->cache;
  params->ret_data = (obj_handle_t)[reader get:key];
  [key release];
  return 0;
}

int
_CacheWriter_alloc_init(void *obj) {
  struct unixcall_cache_alloc_init *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  params->ret_cache = (obj_handle_t)[[CacheWriter alloc] initWithPath:path version:params->version];
  [path release];
  return 0;
}

int
_CacheWriter_set(void *obj) {
  struct unixcall_cache_set *params = obj;
  NSData *key =
      [[NSData alloc] initWithBytesNoCopy:(void *)params->key.ptr length:params->key_length freeWhenDone:false];
  CacheWriter *writer = (CacheWriter *)params->cache;
  [writer set:key value:(dispatch_data_t)params->value_data];
  [key release];
  return 0;
}

#ifndef DXMT_NO_PRIVATE_API

extern void MTLSetShaderCachePath(NSString* path);
extern NSString* MTLGetShaderCachePath();

int
_WMTSetMetalShaderCachePath(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  NSString *path = [[NSString alloc] initWithCString:params->path.ptr encoding:NSUTF8StringEncoding];
  NSString *resolved_path = dxmt_resolve_cache_dir(path, false);
  MTLSetShaderCachePath(resolved_path);
  params->ret_success = [MTLGetShaderCachePath() isEqualToString:resolved_path];
  [path release];
  return 0;
}

#else

int
_WMTSetMetalShaderCachePath(void *obj) {
  struct unixcall_setmetalcachepath *params = obj;
  params->ret_success = 0;
  return 0;
}

#endif
