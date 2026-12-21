/*
 * MIT License
 *
 * Copyright (c) 2026 cam396
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * smc-fan-ctl: Minimal macOS IOKit CLI for reading and writing AppleSMC fan keys.
 *
 * Talks to the AppleSMC user client via IOServiceOpen + IOConnectCallStructMethod
 * (selector 2, 80-byte SMCParamStruct, commands 5/6/8/9).
 *
 * Compile on macOS:
 *   xcrun clang -std=c11 -Wall -Wextra -Werror -O2 \
 *       -framework IOKit -framework CoreFoundation \
 *       tools/smc-fan-ctl.c -o smc-fan-ctl
 */

#include <IOKit/IOKitLib.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SMC_SEL_YPC 2u

#define SMC_CMD_READ_KEY 5u
#define SMC_CMD_WRITE_KEY 6u
#define SMC_CMD_GET_KEY_FROM_INDEX 8u
#define SMC_CMD_GET_KEY_INFO 9u

#define SMC_RESULT_SUCCESS 0x00u
#define SMC_RESULT_KEY_NOT_FOUND 0x84u
#define SMC_RESULT_NOT_WRITABLE 0x86u
#define SMC_RESULT_KEY_SIZE_MISMATCH 0x87u
#define SMC_RESULT_BAD_PARAMETER 0x88u

#define SMC_FOURCC(a, b, c, d)                                                                               \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | ((uint32_t)(uint8_t)(c) << 8) |       \
     (uint32_t)(uint8_t)(d))

#define SMC_TYPE_FLT SMC_FOURCC('f', 'l', 't', ' ')
#define SMC_TYPE_SP78 SMC_FOURCC('s', 'p', '7', '8')
#define SMC_TYPE_FPE2 SMC_FOURCC('f', 'p', 'e', '2')
#define SMC_TYPE_UI32 SMC_FOURCC('u', 'i', '3', '2')
#define SMC_TYPE_UI16 SMC_FOURCC('u', 'i', '1', '6')
#define SMC_TYPE_UI8 SMC_FOURCC('u', 'i', '8', ' ')
#define SMC_TYPE_FDS SMC_FOURCC('{', 'f', 'd', 's')

typedef struct {
    uint8_t major;
    uint8_t minor;
    uint8_t build;
    uint8_t reserved;
    uint16_t release;
} SMCKeyDataVers;

typedef struct {
    uint16_t version;
    uint16_t length;
    uint32_t cpu_plimit;
    uint32_t gpu_plimit;
    uint32_t mem_plimit;
} SMCKeyDataPLimit;

typedef struct {
    uint32_t data_size;
    uint32_t data_type;
    uint8_t data_attributes;
    uint8_t pad[3];
} SMCKeyDataKeyInfo;

typedef struct {
    uint32_t key;               /* +0x00 */
    SMCKeyDataVers vers;        /* +0x04 (6B + 2B pad) */
    uint8_t pad0[2];            /* +0x0A */
    SMCKeyDataPLimit plimit;    /* +0x0C (16B) */
    SMCKeyDataKeyInfo key_info; /* +0x1C (12B) */
    uint8_t result;             /* +0x28 */
    uint8_t status;             /* +0x29 */
    uint8_t data8;              /* +0x2A */
    uint8_t pad1;               /* +0x2B */
    uint32_t data32;            /* +0x2C */
    uint8_t bytes[32];          /* +0x30 */
} SMCParamStruct;

_Static_assert(sizeof(SMCParamStruct) == 80u, "SMCParamStruct must be 80 bytes");
_Static_assert(offsetof(SMCParamStruct, key_info) == 28u, "key_info offset must be 28");
_Static_assert(offsetof(SMCParamStruct, result) == 40u, "result offset must be 40");
_Static_assert(offsetof(SMCParamStruct, data8) == 42u, "data8 offset must be 42");
_Static_assert(offsetof(SMCParamStruct, data32) == 44u, "data32 offset must be 44");
_Static_assert(offsetof(SMCParamStruct, bytes) == 48u, "bytes offset must be 48");

static bool parse_fourcc(const char *s, uint32_t *out) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > 4u) return false;
    uint8_t b[4] = {' ', ' ', ' ', ' '};
    for (size_t i = 0; i < len; ++i) {
        b[i] = (uint8_t)s[i];
    }
    *out = SMC_FOURCC(b[0], b[1], b[2], b[3]);
    return true;
}

static void format_fourcc(uint32_t v, char out[5]) {
    out[0] = (char)((v >> 24) & 0xFFu);
    out[1] = (char)((v >> 16) & 0xFFu);
    out[2] = (char)((v >> 8) & 0xFFu);
    out[3] = (char)(v & 0xFFu);
    for (int i = 0; i < 4; ++i) {
        if (!isprint((unsigned char)out[i])) out[i] = '?';
    }
    out[4] = '\0';
}

static const char *smc_result_name(uint8_t r) {
    switch (r) {
    case SMC_RESULT_SUCCESS:
        return "OK";
    case SMC_RESULT_KEY_NOT_FOUND:
        return "KEY_NOT_FOUND";
    case SMC_RESULT_NOT_WRITABLE:
        return "NOT_WRITABLE";
    case SMC_RESULT_KEY_SIZE_MISMATCH:
        return "KEY_SIZE_MISMATCH";
    case SMC_RESULT_BAD_PARAMETER:
        return "BAD_PARAMETER";
    default:
        return "ERROR";
    }
}

static io_connect_t smc_open(void) {
    CFMutableDictionaryRef matching = IOServiceMatching("AppleSMC");
    if (!matching) {
        fprintf(stderr, "error: IOServiceMatching(\"AppleSMC\") failed\n");
        return MACH_PORT_NULL;
    }
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, matching);
    if (service == MACH_PORT_NULL) {
        fprintf(stderr, "error: AppleSMC service not found\n");
        return MACH_PORT_NULL;
    }
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &conn);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "error: IOServiceOpen(AppleSMC) failed: 0x%08x\n", (unsigned)kr);
        return MACH_PORT_NULL;
    }
    return conn;
}

static int smc_call(io_connect_t conn, const SMCParamStruct *in, SMCParamStruct *out) {
    size_t out_size = sizeof(*out);
    memset(out, 0, sizeof(*out));
    kern_return_t kr = IOConnectCallStructMethod(conn, SMC_SEL_YPC, in, sizeof(*in), out, &out_size);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "error: IOConnectCallStructMethod failed: 0x%08x\n", (unsigned)kr);
        return -1;
    }
    if (out_size < sizeof(*out)) {
        fprintf(stderr, "error: short SMC output struct (%zu bytes)\n", out_size);
        return -1;
    }
    return 0;
}

static int smc_get_key_info(io_connect_t conn, uint32_t key, SMCKeyDataKeyInfo *info, uint8_t *smc_rc) {
    SMCParamStruct in;
    SMCParamStruct out;
    memset(&in, 0, sizeof(in));
    in.key = key;
    in.data8 = SMC_CMD_GET_KEY_INFO;
    if (smc_call(conn, &in, &out) != 0) return -1;
    if (smc_rc) *smc_rc = out.result;
    if (out.result != SMC_RESULT_SUCCESS) return 1;
    *info = out.key_info;
    return 0;
}

static int smc_read_key(io_connect_t conn, uint32_t key, SMCParamStruct *out) {
    SMCKeyDataKeyInfo info;
    uint8_t rc = 0;
    int st = smc_get_key_info(conn, key, &info, &rc);
    if (st < 0) return -1;
    if (st > 0) {
        memset(out, 0, sizeof(*out));
        out->key = key;
        out->result = rc;
        return 1;
    }

    SMCParamStruct in;
    memset(&in, 0, sizeof(in));
    in.key = key;
    in.key_info.data_size = info.data_size;
    in.data8 = SMC_CMD_READ_KEY;
    if (smc_call(conn, &in, out) != 0) return -1;
    if (out->key_info.data_size == 0u) out->key_info = info;
    return (out->result == SMC_RESULT_SUCCESS) ? 0 : 1;
}

static int smc_write_key(io_connect_t conn, uint32_t key, uint32_t data_type, uint32_t data_size,
                         const uint8_t *bytes, uint8_t *smc_rc) {
    if (data_size > sizeof(((SMCParamStruct *)0)->bytes)) return -1;
    SMCParamStruct in;
    SMCParamStruct out;
    memset(&in, 0, sizeof(in));
    in.key = key;
    in.key_info.data_type = data_type;
    in.key_info.data_size = data_size;
    in.data8 = SMC_CMD_WRITE_KEY;
    memcpy(in.bytes, bytes, data_size);
    if (smc_call(conn, &in, &out) != 0) return -1;
    if (smc_rc) *smc_rc = out.result;
    return (out.result == SMC_RESULT_SUCCESS) ? 0 : 1;
}

static void format_value(uint32_t type, uint32_t size, const uint8_t *b, char *buf, size_t buf_sz) {
    if (type == SMC_TYPE_FLT && size == 4u) {
        uint32_t bits =
            (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
        float f = 0.0f;
        memcpy(&f, &bits, sizeof(f));
        snprintf(buf, buf_sz, "%.2f", (double)f);
    } else if (type == SMC_TYPE_SP78 && size == 2u) {
        int16_t raw = (int16_t)(((uint16_t)b[0] << 8) | b[1]);
        snprintf(buf, buf_sz, "%.2f", (double)raw / 256.0);
    } else if (type == SMC_TYPE_FPE2 && size == 2u) {
        uint16_t raw = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
        snprintf(buf, buf_sz, "%.2f", (double)raw / 4.0);
    } else if (type == SMC_TYPE_UI8 && size == 1u) {
        snprintf(buf, buf_sz, "%u", (unsigned)b[0]);
    } else if (type == SMC_TYPE_UI16 && size == 2u) {
        uint16_t raw = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
        snprintf(buf, buf_sz, "%u (0x%04x)", (unsigned)raw, (unsigned)raw);
    } else if (type == SMC_TYPE_UI32 && size == 4u) {
        uint32_t raw =
            ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
        snprintf(buf, buf_sz, "%u (0x%08x)", raw, raw);
    } else if (type == SMC_TYPE_FDS && size == 16u) {
        char name[13];
        for (size_t i = 0; i < 12u; ++i) {
            uint8_t c = b[4u + i];
            name[i] = (c == 0u) ? '\0' : (isprint(c) ? (char)c : '?');
        }
        name[12] = '\0';
        snprintf(buf, buf_sz, "\"%s\" (type=%u zone=%u loc=%u)", name, (unsigned)b[0], (unsigned)b[1],
                 (unsigned)b[2]);
    } else {
        snprintf(buf, buf_sz, "(raw)");
    }
}

static void print_hex(const uint8_t *b, uint32_t size) {
    uint32_t n = (size <= 32u) ? size : 32u;
    for (uint32_t i = 0; i < n; ++i) {
        printf("%02x", b[i]);
    }
}

static void print_key_row(const SMCParamStruct *out) {
    char key_s[5];
    char type_s[5];
    char val_s[96];
    format_fourcc(out->key, key_s);
    format_fourcc(out->key_info.data_type, type_s);
    format_value(out->key_info.data_type, out->key_info.data_size, out->bytes, val_s, sizeof(val_s));
    const char *rw = (out->key_info.data_attributes & 0x40u) ? "RW" : "RO";
    printf("%-4s  type=%-4s  size=%2u  attr=0x%02x (%s)  val=%-28s  hex=", key_s, type_s,
           out->key_info.data_size, (unsigned)out->key_info.data_attributes, rw, val_s);
    print_hex(out->bytes, out->key_info.data_size);
    printf("\n");
}

static bool parse_hex_bytes(const char *hex, uint8_t *out, uint32_t *out_len) {
    if (!hex || hex[0] == '\0') return false;
    if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) hex += 2;
    size_t len = strlen(hex);
    if (len == 0u || (len % 2u) != 0u || (len / 2u) > 32u) return false;
    for (size_t i = 0; i < len / 2u; ++i) {
        char pair[3] = {hex[2u * i], hex[2u * i + 1u], '\0'};
        if (!isxdigit((unsigned char)pair[0]) || !isxdigit((unsigned char)pair[1])) return false;
        out[i] = (uint8_t)strtoul(pair, NULL, 16);
    }
    *out_len = (uint32_t)(len / 2u);
    return true;
}

static bool encode_value(uint32_t type, uint32_t *size, const char *val_str, uint8_t *out) {
    char *end = NULL;
    errno = 0;
    if (type == SMC_TYPE_FLT) {
        float f = strtof(val_str, &end);
        if (end == val_str || *end != '\0' || errno == ERANGE || !isfinite(f)) return false;
        uint32_t bits = 0;
        memcpy(&bits, &f, sizeof(bits));
        out[0] = (uint8_t)(bits & 0xFFu);
        out[1] = (uint8_t)((bits >> 8) & 0xFFu);
        out[2] = (uint8_t)((bits >> 16) & 0xFFu);
        out[3] = (uint8_t)((bits >> 24) & 0xFFu);
        *size = 4u;
        return true;
    }
    if (type == SMC_TYPE_UI8) {
        unsigned long v = strtoul(val_str, &end, 0);
        if (end == val_str || *end != '\0' || errno == ERANGE || v > 0xFFul) return false;
        out[0] = (uint8_t)v;
        *size = 1u;
        return true;
    }
    if (type == SMC_TYPE_UI16) {
        unsigned long v = strtoul(val_str, &end, 0);
        if (end == val_str || *end != '\0' || errno == ERANGE || v > 0xFFFFul) return false;
        out[0] = (uint8_t)((v >> 8) & 0xFFu);
        out[1] = (uint8_t)(v & 0xFFu);
        *size = 2u;
        return true;
    }
    if (type == SMC_TYPE_UI32) {
        unsigned long long v = strtoull(val_str, &end, 0);
        if (end == val_str || *end != '\0' || errno == ERANGE || v > 0xFFFFFFFFull) return false;
        out[0] = (uint8_t)((v >> 24) & 0xFFu);
        out[1] = (uint8_t)((v >> 16) & 0xFFu);
        out[2] = (uint8_t)((v >> 8) & 0xFFu);
        out[3] = (uint8_t)(v & 0xFFu);
        *size = 4u;
        return true;
    }
    if (type == SMC_TYPE_FPE2) {
        double d = strtod(val_str, &end);
        if (end == val_str || *end != '\0' || !isfinite(d) || d < 0.0 || d > 16383.75) return false;
        uint16_t raw = (uint16_t)llround(d * 4.0);
        out[0] = (uint8_t)((raw >> 8) & 0xFFu);
        out[1] = (uint8_t)(raw & 0xFFu);
        *size = 2u;
        return true;
    }
    if (type == SMC_TYPE_SP78) {
        double d = strtod(val_str, &end);
        if (end == val_str || *end != '\0' || !isfinite(d) || d < -128.0 || d > 127.996) return false;
        int16_t raw = (int16_t)llround(d * 256.0);
        out[0] = (uint8_t)(((uint16_t)raw >> 8) & 0xFFu);
        out[1] = (uint8_t)((uint16_t)raw & 0xFFu);
        *size = 2u;
        return true;
    }
    return false;
}

static int cmd_list(io_connect_t conn) {
    uint32_t count = 0;
    SMCParamStruct out;
    if (smc_read_key(conn, SMC_FOURCC('#', 'K', 'E', 'Y'), &out) == 0 && out.key_info.data_size == 4u) {
        count = ((uint32_t)out.bytes[0] << 24) | ((uint32_t)out.bytes[1] << 16) |
                ((uint32_t)out.bytes[2] << 8) | (uint32_t)out.bytes[3];
    }
    const uint32_t limit = (count > 0u) ? count : 1024u;
    for (uint32_t i = 0; i < limit; ++i) {
        SMCParamStruct in;
        SMCParamStruct idx_out;
        memset(&in, 0, sizeof(in));
        in.data8 = SMC_CMD_GET_KEY_FROM_INDEX;
        in.data32 = i;
        if (smc_call(conn, &in, &idx_out) != 0) return 1;
        if (idx_out.result != SMC_RESULT_SUCCESS) {
            if (count == 0u && idx_out.result == SMC_RESULT_KEY_NOT_FOUND) break;
            fprintf(stderr, "index %u: SMC result 0x%02x (%s)\n", i, (unsigned)idx_out.result,
                    smc_result_name(idx_out.result));
            continue;
        }
        SMCParamStruct val_out;
        int rc = smc_read_key(conn, idx_out.key, &val_out);
        if (rc < 0) return 1;
        if (rc > 0) {
            char ks[5];
            format_fourcc(idx_out.key, ks);
            printf("%-4s  result=0x%02x (%s)\n", ks, (unsigned)val_out.result,
                   smc_result_name(val_out.result));
        } else {
            print_key_row(&val_out);
        }
    }
    return 0;
}

static int cmd_info(io_connect_t conn, const char *key_str) {
    uint32_t key = 0;
    if (!parse_fourcc(key_str, &key)) {
        fprintf(stderr, "error: invalid SMC key \"%s\" (expected 1-4 chars)\n", key_str);
        return 2;
    }
    SMCKeyDataKeyInfo info;
    uint8_t rc = 0;
    int st = smc_get_key_info(conn, key, &info, &rc);
    if (st < 0) return 1;
    char ks[5];
    format_fourcc(key, ks);
    if (st > 0) {
        fprintf(stderr, "error: key %s info failed: 0x%02x (%s)\n", ks, (unsigned)rc, smc_result_name(rc));
        return 1;
    }
    char ts[5];
    format_fourcc(info.data_type, ts);
    const char *rw = (info.data_attributes & 0x40u) ? "RW" : "RO";
    printf("%-4s  type=%-4s  size=%u  attr=0x%02x (%s)\n", ks, ts, info.data_size,
           (unsigned)info.data_attributes, rw);
    return 0;
}

static int cmd_read(io_connect_t conn, const char *key_str) {
    uint32_t key = 0;
    if (!parse_fourcc(key_str, &key)) {
        fprintf(stderr, "error: invalid SMC key \"%s\" (expected 1-4 chars)\n", key_str);
        return 2;
    }
    SMCParamStruct out;
    int st = smc_read_key(conn, key, &out);
    if (st < 0) return 1;
    if (st > 0) {
        char ks[5];
        format_fourcc(key, ks);
        fprintf(stderr, "error: read %s failed: 0x%02x (%s)\n", ks, (unsigned)out.result,
                smc_result_name(out.result));
        return 1;
    }
    print_key_row(&out);
    return 0;
}

static int cmd_write(io_connect_t conn, int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: smc-fan-ctl write <KEY> <VALUE> [--type <TYPE>]\n"
                        "       smc-fan-ctl write <KEY> --raw <HEX> [--type <TYPE>]\n");
        return 2;
    }
    uint32_t key = 0;
    if (!parse_fourcc(argv[0], &key)) {
        fprintf(stderr, "error: invalid SMC key \"%s\" (expected 1-4 chars)\n", argv[0]);
        return 2;
    }

    const char *val_str = NULL;
    const char *raw_hex = NULL;
    const char *type_override = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--type") == 0 && i + 1 < argc) {
            type_override = argv[++i];
        } else if (strcmp(argv[i], "--raw") == 0 && i + 1 < argc) {
            raw_hex = argv[++i];
        } else if (!val_str) {
            val_str = argv[i];
        } else {
            fprintf(stderr, "error: unexpected argument \"%s\"\n", argv[i]);
            return 2;
        }
    }
    if (!val_str && !raw_hex) {
        fprintf(stderr, "error: missing value or --raw <HEX>\n");
        return 2;
    }

    SMCKeyDataKeyInfo info;
    memset(&info, 0, sizeof(info));
    uint8_t info_rc = 0;
    int info_st = smc_get_key_info(conn, key, &info, &info_rc);
    if (info_st < 0) return 1;

    uint32_t data_type = info.data_type;
    if (type_override) {
        if (!parse_fourcc(type_override, &data_type)) {
            fprintf(stderr, "error: invalid --type \"%s\"\n", type_override);
            return 2;
        }
    } else if (info_st > 0) {
        char ks[5];
        format_fourcc(key, ks);
        fprintf(stderr, "error: key %s info failed: 0x%02x (%s) (pass --type to override)\n", ks,
                (unsigned)info_rc, smc_result_name(info_rc));
        return 1;
    }

    uint8_t bytes[32];
    memset(bytes, 0, sizeof(bytes));
    uint32_t data_size = info.data_size;
    if (raw_hex) {
        if (!parse_hex_bytes(raw_hex, bytes, &data_size)) {
            fprintf(stderr, "error: invalid hex payload \"%s\"\n", raw_hex);
            return 2;
        }
    } else {
        if (!encode_value(data_type, &data_size, val_str, bytes)) {
            char ts[5];
            format_fourcc(data_type, ts);
            fprintf(stderr, "error: cannot encode \"%s\" as type '%s'\n", val_str, ts);
            return 2;
        }
    }

    uint8_t wrc = 0;
    int wst = smc_write_key(conn, key, data_type, data_size, bytes, &wrc);
    if (wst < 0) return 1;
    char ks[5];
    char ts[5];
    format_fourcc(key, ks);
    format_fourcc(data_type, ts);
    if (wst > 0) {
        fprintf(stderr, "error: write %s (%s, %u B) rejected: 0x%02x (%s)\n", ks, ts, data_size,
                (unsigned)wrc, smc_result_name(wrc));
        return 1;
    }
    printf("wrote %-4s  type=%-4s  size=%u  hex=", ks, ts, data_size);
    print_hex(bytes, data_size);
    printf("  result=0x00 (OK)\n");
    return 0;
}

static int cmd_status(io_connect_t conn) {
    static const char *const kKeys[] = {"FNum", "F0ID", "F0Md", "F0md", "FS! ", "Ftst",
                                        "F0Ac", "F0Tg", "F0Mn", "F0Mx", "Tp01"};
    for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) {
        uint32_t key = 0;
        parse_fourcc(kKeys[i], &key);
        SMCParamStruct out;
        int st = smc_read_key(conn, key, &out);
        if (st < 0) return 1;
        if (st == 0) {
            print_key_row(&out);
        } else {
            printf("%-4s  (unavailable: 0x%02x %s)\n", kKeys[i], (unsigned)out.result,
                   smc_result_name(out.result));
        }
    }
    return 0;
}

static int cmd_set_rpm(io_connect_t conn, const char *rpm_str) {
    char *end = NULL;
    errno = 0;
    float rpm_val = strtof(rpm_str, &end);
    uint8_t rpm_bytes[4];
    uint32_t rpm_size = 4u;
    if (!rpm_str || rpm_str[0] == '\0' || end == rpm_str || *end != '\0' || errno == ERANGE ||
        !isfinite(rpm_val) || rpm_val < 0.0f || !encode_value(SMC_TYPE_FLT, &rpm_size, rpm_str, rpm_bytes)) {
        fprintf(stderr, "error: invalid RPM \"%s\" (expected non-negative finite number)\n",
                rpm_str ? rpm_str : "");
        return 2;
    }

    uint8_t rc = 0;
    int st = smc_write_key(conn, SMC_FOURCC('F', '0', 'T', 'g'), SMC_TYPE_FLT, 4u, rpm_bytes, &rc);
    if (st != 0) {
        fprintf(stderr, "error: setting F0Tg=%s failed (0x%02x %s)\n", rpm_str, (unsigned)rc,
                smc_result_name(rc));
        return 1;
    }

    uint8_t mode_byte[1] = {1u};
    st = smc_write_key(conn, SMC_FOURCC('F', '0', 'M', 'd'), SMC_TYPE_UI8, 1u, mode_byte, &rc);
    if (st != 0) {
        fprintf(stderr, "error: setting F0Md=1 failed (0x%02x %s)\n", (unsigned)rc, smc_result_name(rc));
        return 1;
    }
    printf("manual mode enabled (F0Md=1, F0Tg=%s RPM)\n", rpm_str);
    return cmd_status(conn);
}

static int cmd_auto(io_connect_t conn) {
    uint8_t mode_byte[1] = {0u};
    uint8_t rc = 0;
    int st = smc_write_key(conn, SMC_FOURCC('F', '0', 'M', 'd'), SMC_TYPE_UI8, 1u, mode_byte, &rc);
    if (st != 0) {
        fprintf(stderr, "error: setting F0Md=0 failed (0x%02x %s)\n", (unsigned)rc, smc_result_name(rc));
        return 1;
    }
    printf("automatic mode restored (F0Md=0)\n");
    return cmd_status(conn);
}

static void print_usage(FILE *fp) {
    fprintf(fp, "Usage: smc-fan-ctl <command> [args]\n"
                "\n"
                "Commands:\n"
                "  status                                    Show fan & SoC thermal SMC keys\n"
                "  list                                      Enumerate all AppleSMC keys (cmd 8/9/5)\n"
                "  info  <KEY>                               Query key type, size, and attributes (cmd 9)\n"
                "  read  <KEY>                               Read and decode a key value (cmd 5)\n"
                "  write <KEY> <VALUE> [--type <TYPE>]       Write a typed key value (cmd 6)\n"
                "  write <KEY> --raw <HEX> [--type <TYPE>]   Write raw hex bytes to a key (cmd 6)\n"
                "  set   <RPM>                               Enable manual mode (F0Md=1) and set F0Tg\n"
                "  auto                                      Return fan to automatic mode (F0Md=0)\n"
                "  help                                      Show this help message\n"
                "\n"
                "Examples:\n"
                "  smc-fan-ctl status\n"
                "  smc-fan-ctl read F0Ac\n"
                "  smc-fan-ctl set 4500\n"
                "  smc-fan-ctl write F0Tg 3000 --type fpe2\n"
                "  smc-fan-ctl auto\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "help") == 0) {
        print_usage((argc < 2) ? stderr : stdout);
        return (argc < 2) ? 2 : 0;
    }

    const char *cmd = argv[1];
    io_connect_t conn = smc_open();
    if (conn == MACH_PORT_NULL) return 1;

    int rc = 0;
    if (strcmp(cmd, "list") == 0) {
        rc = cmd_list(conn);
    } else if (strcmp(cmd, "status") == 0) {
        rc = cmd_status(conn);
    } else if (strcmp(cmd, "info") == 0) {
        if (argc != 3) {
            fprintf(stderr, "usage: smc-fan-ctl info <KEY>\n");
            rc = 2;
        } else {
            rc = cmd_info(conn, argv[2]);
        }
    } else if (strcmp(cmd, "read") == 0) {
        if (argc != 3) {
            fprintf(stderr, "usage: smc-fan-ctl read <KEY>\n");
            rc = 2;
        } else {
            rc = cmd_read(conn, argv[2]);
        }
    } else if (strcmp(cmd, "write") == 0) {
        rc = cmd_write(conn, argc - 2, argv + 2);
    } else if (strcmp(cmd, "set") == 0) {
        if (argc != 3) {
            fprintf(stderr, "usage: smc-fan-ctl set <RPM>\n");
            rc = 2;
        } else {
            rc = cmd_set_rpm(conn, argv[2]);
        }
    } else if (strcmp(cmd, "auto") == 0) {
        rc = cmd_auto(conn);
    } else {
        fprintf(stderr, "error: unknown command \"%s\"\n", cmd);
        print_usage(stderr);
        rc = 2;
    }

    IOServiceClose(conn);
    return rc;
}
