// Berry HAP Runtime 软件 TEE 客户端桩（libteec.so）：
// 仅在沙箱内部维护开发者模式开关与基本会话语义，明确不模拟华为真机硬件证书。
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define BHR_TEEC_EXPORT __attribute__((visibility("default")))

typedef uint32_t TEEC_Result;
enum { TEEC_SUCCESS = 0x0, TEEC_ERROR_GENERIC = 0xffff0000u };

typedef struct { uint32_t fd; uint8_t reserved[60]; } TEEC_Context;
typedef struct { uint32_t session_id; uint8_t reserved[60]; } TEEC_Session;
typedef struct { uint32_t timeLow; uint16_t timeMid, timeHiAndVersion; uint8_t clockSeqAndNode[8]; } TEEC_UUID;
typedef struct { uint32_t started; uint32_t paramTypes; uint64_t params[8]; } TEEC_Operation;

static const char* DEV_MODE_FILE = "/data/bhr_developer_mode";

static int read_dev_mode(void) {
    int fd = open(DEV_MODE_FILE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 1; // 虚拟空间默认允许本机签名包安装与调试
    char c = '1';
    ssize_t n = read(fd, &c, 1);
    close(fd);
    return (n == 1 && c == '0') ? 0 : 1;
}

static void write_dev_mode(int on) {
    int fd = open(DEV_MODE_FILE, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    char c = on ? '1' : '0';
    (void)write(fd, &c, 1);
    close(fd);
}

BHR_TEEC_EXPORT TEEC_Result TEEC_InitializeContext(const char* name, TEEC_Context* ctx) {
    (void)name;
    if (!ctx) return TEEC_ERROR_GENERIC;
    memset(ctx, 0, sizeof(*ctx));
    ctx->fd = 1;
    return TEEC_SUCCESS;
}

BHR_TEEC_EXPORT void TEEC_FinalizeContext(TEEC_Context* ctx) {
    if (ctx) ctx->fd = 0;
}

BHR_TEEC_EXPORT TEEC_Result TEEC_OpenSession(
    TEEC_Context* ctx, TEEC_Session* session, const TEEC_UUID* dest,
    uint32_t connMethod, const void* connData, TEEC_Operation* op, uint32_t* returnOrigin) {
    (void)ctx; (void)dest; (void)connMethod; (void)connData; (void)op;
    if (returnOrigin) *returnOrigin = 4;
    if (!session) return TEEC_ERROR_GENERIC;
    memset(session, 0, sizeof(*session));
    session->session_id = 1;
    return TEEC_SUCCESS;
}

BHR_TEEC_EXPORT void TEEC_CloseSession(TEEC_Session* session) {
    if (session) session->session_id = 0;
}

BHR_TEEC_EXPORT TEEC_Result TEEC_InvokeCommand(
    TEEC_Session* session, uint32_t commandID, TEEC_Operation* op, uint32_t* returnOrigin) {
    (void)session;
    if (returnOrigin) *returnOrigin = 4;
    if (op && commandID == 1) {
        // 查询开发者模式状态
        op->params[0] = (uint64_t)read_dev_mode();
    } else if (op && commandID == 2) {
        // 切换开发者模式状态
        write_dev_mode(op->params[0] != 0);
    }
    return TEEC_SUCCESS;
}
