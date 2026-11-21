/* The file system as a program uses it: the title's own files (from a dump's
 * folder or a .wua: the test runs on both) and the save folder. */
#include "cafe.h"

const char qilin_test_name[] = "fs";

typedef struct { uint8_t bytes[0x1700]; } __attribute__((aligned(8))) FSClient;
typedef struct { uint8_t bytes[0xA80]; } __attribute__((aligned(8))) FSCmdBlock;
typedef struct {
    uint32_t flags, mode, owner, group, size, alloc_size;
    uint8_t rest[0x64 - 24];
} FSStat;
typedef struct {
    FSStat stat;
    char name[256];
} FSDirectoryEntry;
typedef void (*FSAsyncCallback)(FSClient *, FSCmdBlock *, int32_t, uint32_t);
typedef struct {
    FSAsyncCallback callback;
    uint32_t param;
    OSMessageQueue *queue;
} FSAsyncData;
typedef struct {
    FSAsyncData data;
    uint32_t message[4];
    FSClient *client;
    FSCmdBlock *block;
    int32_t status;
} FSAsyncResult;

#define ALL 0xFFFFFFFFu
#define END (-2)
#define NOT_FOUND (-6)
#define PERMISSION (-10)

void FSInit(void);
int32_t FSAddClient(FSClient *client, uint32_t mask);
void FSInitCmdBlock(FSCmdBlock *block);
int32_t FSGetStat(FSClient *, FSCmdBlock *, const char *path, FSStat *stat, uint32_t mask);
int32_t FSOpenFile(FSClient *, FSCmdBlock *, const char *path, const char *mode, int32_t *handle, uint32_t mask);
int32_t FSCloseFile(FSClient *, FSCmdBlock *, int32_t handle, uint32_t mask);
int32_t FSReadFile(FSClient *, FSCmdBlock *, void *buffer, uint32_t size, uint32_t count, int32_t handle, uint32_t flag,
                   uint32_t mask);
int32_t FSReadFileWithPos(FSClient *, FSCmdBlock *, void *buffer, uint32_t size, uint32_t count, uint32_t pos,
                          int32_t handle, uint32_t flag, uint32_t mask);
int32_t FSWriteFile(FSClient *, FSCmdBlock *, const void *buffer, uint32_t size, uint32_t count, int32_t handle,
                    uint32_t flag, uint32_t mask);
int32_t FSSetPosFile(FSClient *, FSCmdBlock *, int32_t handle, uint32_t pos, uint32_t mask);
int32_t FSGetPosFile(FSClient *, FSCmdBlock *, int32_t handle, uint32_t *pos, uint32_t mask);
int32_t FSGetStatFile(FSClient *, FSCmdBlock *, int32_t handle, FSStat *stat, uint32_t mask);
int32_t FSOpenDir(FSClient *, FSCmdBlock *, const char *path, int32_t *handle, uint32_t mask);
int32_t FSReadDir(FSClient *, FSCmdBlock *, int32_t handle, FSDirectoryEntry *entry, uint32_t mask);
int32_t FSCloseDir(FSClient *, FSCmdBlock *, int32_t handle, uint32_t mask);
int32_t FSMakeDir(FSClient *, FSCmdBlock *, const char *path, uint32_t mask);
int32_t FSRemove(FSClient *, FSCmdBlock *, const char *path, uint32_t mask);
int32_t FSRename(FSClient *, FSCmdBlock *, const char *from, const char *to, uint32_t mask);
int32_t FSChangeDir(FSClient *, FSCmdBlock *, const char *path, uint32_t mask);
int32_t FSGetCwd(FSClient *, FSCmdBlock *, char *out, uint32_t size, uint32_t mask);
int32_t FSOpenFileAsync(FSClient *, FSCmdBlock *, const char *path, const char *mode, int32_t *handle, uint32_t mask,
                        const FSAsyncData *data);
int32_t FSGetStatAsync(FSClient *, FSCmdBlock *, const char *path, FSStat *stat, uint32_t mask, const FSAsyncData *data);
FSAsyncResult *FSGetAsyncResult(OSMessage *message);

int32_t SAVEInit(void);
int32_t SAVEInitSaveDir(uint8_t account);
int32_t SAVEGetSharePath(uint8_t account, char *out, uint32_t size);
int32_t SAVEOpenFile(FSClient *, FSCmdBlock *, uint8_t account, const char *path, const char *mode, int32_t *handle,
                     uint32_t mask);
int32_t SAVEGetStat(FSClient *, FSCmdBlock *, uint8_t account, const char *path, FSStat *stat, uint32_t mask);
int32_t SAVERemove(FSClient *, FSCmdBlock *, uint8_t account, const char *path, uint32_t mask);
int32_t SAVERename(FSClient *, FSCmdBlock *, uint8_t account, const char *from, const char *to, uint32_t mask);
int32_t SAVEGetFreeSpaceSize(FSClient *, FSCmdBlock *, uint8_t account, uint64_t *free, uint32_t mask);
int32_t SAVEFlushQuota(FSClient *, FSCmdBlock *, uint8_t account, uint32_t mask);
int32_t SAVEOpenFileAsync(FSClient *, FSCmdBlock *, uint8_t account, const char *path, const char *mode,
                          int32_t *handle, uint32_t mask, const FSAsyncData *data);

static FSClient client;
static FSCmdBlock block;
static uint8_t buffer[1024];

static int same(const char *a, const char *b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static void test_content(void) {
    FSStat st;
    CHECK_EQ(FSGetStat(&client, &block, "/vol/content/readme.TXT", &st, ALL), 0); /* any case */
    CHECK_EQ(st.size, 23);
    CHECK(st.flags & 0x01000000);
    CHECK_EQ(FSGetStat(&client, &block, "/vol/content/sub", &st, ALL), 0);
    CHECK(st.flags & 0x80000000);
    CHECK_EQ(FSGetStat(&client, &block, "/vol/content/missing.txt", &st, ALL), NOT_FOUND);
    CHECK_EQ(FSGetStat(&client, &block, "/vol/meta/meta.xml", &st, ALL), 0);

    int32_t h = -1;
    CHECK_EQ(FSOpenFile(&client, &block, "/vol/content/Readme.txt", "r", &h, ALL), 0);
    CHECK_EQ(FSReadFile(&client, &block, buffer, 1, 100, h, 0, ALL), 23);
    CHECK(memcmp(buffer, "hello from the content\n", 23) == 0);
    CHECK_EQ(FSReadFile(&client, &block, buffer, 1, 100, h, 0, ALL), 0);
    CHECK_EQ(FSSetPosFile(&client, &block, h, 6, ALL), 0);
    CHECK_EQ(FSReadFile(&client, &block, buffer, 4, 1, h, 0, ALL), 1);
    CHECK(memcmp(buffer, "from", 4) == 0);
    uint32_t pos = 0;
    FSGetPosFile(&client, &block, h, &pos, ALL);
    CHECK_EQ(pos, 10);
    CHECK_EQ(FSWriteFile(&client, &block, "x", 1, 1, h, 0, ALL), -9); /* opened for reading */
    CHECK_EQ(FSCloseFile(&client, &block, h, ALL), 0);
    CHECK_EQ(FSOpenFile(&client, &block, "/vol/content/new.txt", "w", &h, ALL), PERMISSION);

    /* Across the archive's 64 KiB blocks. */
    CHECK_EQ(FSOpenFile(&client, &block, "/vol/content/sub/data.bin", "r", &h, ALL), 0);
    CHECK_EQ(FSReadFileWithPos(&client, &block, buffer, 1, 200, 65500, h, 0, ALL), 200);
    int right = 1;
    for (int i = 0; i < 200; ++i)
        if (buffer[i] != (uint8_t)((65500 + i) % 251)) right = 0;
    CHECK(right);
    CHECK_EQ(FSGetStatFile(&client, &block, h, &st, ALL), 0);
    CHECK_EQ(st.size, 76800);
    FSCloseFile(&client, &block, h, ALL);

    FSDirectoryEntry e;
    int32_t d = -1;
    CHECK_EQ(FSOpenDir(&client, &block, "/vol/content", &d, ALL), 0);
    int files = 0, dirs = 0, readme = 0;
    while (FSReadDir(&client, &block, d, &e, ALL) == 0) {
        if (e.stat.flags & 0x80000000) ++dirs;
        else ++files;
        if (same(e.name, "Readme.txt")) readme = 1;
    }
    CHECK_EQ(FSReadDir(&client, &block, d, &e, ALL), END);
    CHECK_EQ(files, 1);
    CHECK_EQ(dirs, 1);
    CHECK(readme);
    FSCloseDir(&client, &block, d, ALL);
}

static void test_saves(void) {
    FSStat st;
    int32_t h = -1;
    for (int i = 0; i < 100; ++i) buffer[i] = (uint8_t)i;
    FSRemove(&client, &block, "/vol/save/test.dat", ALL); /* from a run that stopped half way */
    FSRemove(&client, &block, "/vol/save/renamed.dat", ALL);
    CHECK_EQ(FSOpenFile(&client, &block, "/vol/save/test.dat", "w", &h, ALL), 0);
    CHECK_EQ(FSWriteFile(&client, &block, buffer, 10, 10, h, 0, ALL), 10);
    FSCloseFile(&client, &block, h, ALL);
    CHECK_EQ(FSOpenFile(&client, &block, "/vol/save/test.dat", "a", &h, ALL), 0);
    CHECK_EQ(FSWriteFile(&client, &block, buffer, 1, 10, h, 0, ALL), 10);
    FSCloseFile(&client, &block, h, ALL);
    CHECK_EQ(FSGetStat(&client, &block, "/vol/save/test.dat", &st, ALL), 0);
    CHECK_EQ(st.size, 110);
    CHECK_EQ(FSRename(&client, &block, "/vol/save/test.dat", "/vol/save/renamed.dat", ALL), 0);
    CHECK_EQ(FSGetStat(&client, &block, "/vol/save/test.dat", &st, ALL), NOT_FOUND);
    CHECK_EQ(FSOpenFile(&client, &block, "/vol/save/renamed.dat", "r", &h, ALL), 0);
    memset(buffer, 0, 200);
    CHECK_EQ(FSReadFile(&client, &block, buffer, 1, 200, h, 0, ALL), 110);
    CHECK(buffer[99] == 99 && buffer[109] == 9);
    FSCloseFile(&client, &block, h, ALL);
    CHECK_EQ(FSRemove(&client, &block, "/vol/save/renamed.dat", ALL), 0);

    FSRemove(&client, &block, "/vol/save/folder/x.txt", ALL);
    FSRemove(&client, &block, "/vol/save/folder", ALL);
    CHECK_EQ(FSMakeDir(&client, &block, "/vol/save/folder", ALL), 0);
    CHECK_EQ(FSChangeDir(&client, &block, "/vol/save/folder", ALL), 0);
    char cwd[64];
    CHECK_EQ(FSGetCwd(&client, &block, cwd, sizeof cwd, ALL), 0);
    CHECK(same(cwd, "/vol/save/folder"));
    CHECK_EQ(FSOpenFile(&client, &block, "x.txt", "w", &h, ALL), 0); /* relative to it */
    FSCloseFile(&client, &block, h, ALL);
    CHECK_EQ(FSGetStat(&client, &block, "/vol/save/folder/x.txt", &st, ALL), 0);
    CHECK_EQ(FSRemove(&client, &block, "x.txt", ALL), 0);
    CHECK_EQ(FSChangeDir(&client, &block, "..", ALL), 0);
    CHECK_EQ(FSRemove(&client, &block, "folder", ALL), 0);
}

static OSEvent done;
static volatile int32_t async_status = 99;
static volatile uint32_t async_param;
static void finished(FSClient *c, FSCmdBlock *b, int32_t status, uint32_t param) {
    if (c == &client && b == &block) async_status = status;
    async_param = param;
    OSSignalEvent(&done);
}

static void test_async(void) {
    OSInitEvent(&done, 0, OS_EVENT_MODE_AUTO);
    int32_t h = -1;
    FSAsyncData data = {finished, 1234, 0};
    CHECK_EQ(FSOpenFileAsync(&client, &block, "/vol/content/Readme.txt", "r", &h, ALL, &data), 0);
    OSWaitEvent(&done);
    CHECK_EQ(async_status, 0);
    CHECK_EQ(async_param, 1234);
    CHECK(h > 0);
    FSCloseFile(&client, &block, h, ALL);

    OSMessageQueue queue;
    OSMessage messages[2], m;
    OSInitMessageQueue(&queue, messages, 2);
    FSStat st;
    FSAsyncData by_message = {0, 0, &queue};
    CHECK_EQ(FSGetStatAsync(&client, &block, "/vol/content/missing", &st, ALL, &by_message), 0);
    CHECK(OSReceiveMessage(&queue, &m, OS_MESSAGE_FLAGS_BLOCKING));
    FSAsyncResult *r = FSGetAsyncResult(&m);
    CHECK(r->block == &block && r->client == &client);
    CHECK_EQ(r->status, NOT_FOUND);
}

static void test_nn_save(void) {
    char path[64];
    CHECK_EQ(SAVEInit(), 0);
    CHECK_EQ(SAVEInitSaveDir(1), 0);
    CHECK_EQ(SAVEGetSharePath(0xFF, path, sizeof path), 0);
    CHECK(same(path, "/vol/save/common"));

    int32_t h = -1;
    FSStat st;
    SAVERemove(&client, &block, 1, "slot.dat", ALL);
    SAVERemove(&client, &block, 1, "slot2.dat", ALL);
    CHECK_EQ(SAVEOpenFile(&client, &block, 1, "slot.dat", "w", &h, ALL), 0);
    CHECK_EQ(FSWriteFile(&client, &block, "zelda", 1, 5, h, 0, ALL), 5);
    FSCloseFile(&client, &block, h, ALL);
    /* The same file through the file system: the account's own folder. */
    CHECK_EQ(FSGetStat(&client, &block, "/vol/save/80000001/slot.dat", &st, ALL), 0);
    CHECK_EQ(st.size, 5);
    CHECK_EQ(SAVEGetStat(&client, &block, 1, "/slot.dat", &st, ALL), 0);
    CHECK_EQ(SAVERename(&client, &block, 1, "slot.dat", "slot2.dat", ALL), 0);
    CHECK_EQ(SAVEGetStat(&client, &block, 1, "slot.dat", &st, ALL), NOT_FOUND);
    CHECK_EQ(SAVEGetStat(&client, &block, 0xFF, "slot2.dat", &st, ALL), NOT_FOUND); /* not in common */

    OSInitEvent(&done, 0, OS_EVENT_MODE_AUTO);
    FSAsyncData data = {finished, 7, 0};
    async_status = 99;
    CHECK_EQ(SAVEOpenFileAsync(&client, &block, 1, "slot2.dat", "r", &h, ALL, &data), 0);
    OSWaitEvent(&done);
    CHECK_EQ(async_status, 0);
    CHECK_EQ(FSReadFile(&client, &block, buffer, 1, 16, h, 0, ALL), 5);
    CHECK(memcmp(buffer, "zelda", 5) == 0);
    FSCloseFile(&client, &block, h, ALL);
    CHECK_EQ(SAVERemove(&client, &block, 1, "slot2.dat", ALL), 0);

    uint64_t free = 0;
    CHECK_EQ(SAVEGetFreeSpaceSize(&client, &block, 1, &free, ALL), 0);
    CHECK(free > 0);
    CHECK_EQ(SAVEFlushQuota(&client, &block, 1, ALL), 0);
}

void qilin_test(void) {
    FSInit();
    CHECK_EQ(FSAddClient(&client, ALL), 0);
    FSInitCmdBlock(&block);
    test_content();
    test_saves();
    test_async();
    test_nn_save();
}
