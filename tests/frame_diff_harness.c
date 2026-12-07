/*
 * minirpc - 帧解析器差分测试 harness（C 侧）
 *
 * 用途：把「同一段字节流、同一分片粒度」喂给 C 侧 mrpc_frame_feed，
 * 打印出每次喂入后的事件序列，供 Python 侧逐条比对。
 *
 * 这一对测试存在的理由：框架的核心卖点是「C 与 Python 两端逐字节对齐」，
 * 但两侧的帧解析器曾经各自演化、在分片边界上分叉（C 侧把同一帧连吐 3 次，
 * Python 侧正确）。差分测试是唯一能持续守住这条承诺的手段，
 * 因此它被固化进 tools/build.sh 作为构建门禁。
 *
 * 输入格式（stdin，逐行）：
 *   case <id>
 *   stream <hex>            字节流（十六进制，空格分隔亦可）
 *   chunks <n> <n> ...      分片长度；最后一片取剩余全部
 *   end
 *
 * 输出格式（stdout）：
 *   case <id>
 *   ok <hex>                交付了一帧（内容为整帧）
 *   more                    还需要更多数据
 *   rest <hex>              用例结束时缓冲里残留的未处理字节
 *   end
 *
 * 「rest」这一行让比对更严：它比对的不是「吐出的帧」，而是**缓冲区的
 * 逐字节状态**。两侧的未处理区必须完全一致（含被丢弃的垃圾字节），
 * 否则说明两侧的裁剪/重同步策略不同 —— 只比对吐出的帧可能漏掉这种分叉。
 * 收尾时解析器已丢弃已交付区，buf[0..len) 即未处理区。
 */


#include "minirpc_frame.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ 小工具 */

static char *read_line(FILE *f)
{
    size_t cap = 256;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    int c;

    if (buf == NULL) {
        return NULL;
    }
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') {
            break;
        }
        if (len + 1 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (nb == NULL) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        buf[len++] = (char)c;
    }
    if (c == EOF && len == 0) {
        free(buf);
        return NULL;
    }
    buf[len] = '\0';
    return buf;
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* 解析十六进制串（忽略空白）；返回字节数，失败返回 -1 */
static long parse_hex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    int hi = -1;

    for (const char *p = s; *p != '\0'; ++p) {
        if (*p == ' ' || *p == '\t' || *p == '\r') {
            continue;
        }
        int v = hex_digit((unsigned char)*p);
        if (v < 0) {
            return -1;
        }
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= cap) {
                return -1;
            }
            out[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    if (hi >= 0) {
        return -1; /* 奇数个十六进制字符 */
    }
    return (long)n;
}

/* ------------------------------------------------------------ 主流程 */

static void print_hex(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        printf("%02x", data[i]);
    }
}

int main(void)
{
    char *line = NULL;

    while ((line = read_line(stdin)) != NULL) {
        if (strncmp(line, "case ", 5) == 0) {
            char id[128];
            snprintf(id, sizeof(id), "%s", line + 5);

            uint8_t *stream = NULL;
            size_t stream_cap = 0;
            size_t stream_len = 0;
            size_t *chunks = NULL;
            size_t chunk_count = 0;

            /* 读取 stream / chunks 两行 */
            for (int i = 0; i < 2; ++i) {
                char *l = read_line(stdin);
                if (l == NULL) {
                    break;
                }
                if (strncmp(l, "stream ", 7) == 0) {
                    size_t hexlen = strlen(l + 7);
                    uint8_t *tmp = (uint8_t *)malloc(hexlen / 2 + 2);
                    if (tmp == NULL) {
                        free(l);
                        break;
                    }
                    long n = parse_hex(l + 7, tmp, hexlen / 2 + 2);
                    if (n < 0) {
                        fprintf(stderr, "harness: stream 十六进制非法\n");
                        free(tmp);
                        free(l);
                        free(stream);
                        free(chunks);
                        free(line);
                        return 2;
                    }
                    free(stream);
                    stream = tmp;
                    stream_len = (size_t)n;
                    stream_cap = hexlen / 2 + 2;                } else if (strncmp(l, "chunks ", 7) == 0) {
                    const char *p = l + 7;
                    size_t cap = 16;
                    chunks = (size_t *)malloc(cap * sizeof(size_t));
                    while (*p != '\0') {
                        while (*p == ' ' || *p == '\t') {
                            p++;
                        }
                        if (*p == '\0') {
                            break;
                        }
                        char *endp = NULL;
                        unsigned long v = strtoul(p, &endp, 10);
                        if (endp == p) {
                            break;
                        }
                        p = endp;
                        if (chunk_count == cap) {
                            cap *= 2;
                            size_t *nc = (size_t *)realloc(chunks, cap * sizeof(size_t));
                            if (nc == NULL) {
                                free(l);
                                free(stream);
                                free(chunks);
                                free(line);
                                return 2;
                            }
                            chunks = nc;
                        }
                        chunks[chunk_count++] = (size_t)v;
                    }
                }
                free(l);
            }

            /* 跑一遍解析 */
            printf("case %s\n", id);
            mrpc_frame_parser p;
            mrpc_frame_parser_init(&p);

            size_t offset = 0;
            for (size_t i = 0; i < chunk_count && offset < stream_len; ++i) {
                size_t take = chunks[i];
                if (take > stream_len - offset) {
                    take = stream_len - offset;
                }
                mrpc_parse_result r = mrpc_frame_feed(&p, stream + offset, take);
                offset += take;
                if (r == MRPC_PARSE_OK) {
                    printf("ok ");
                    print_hex(p.buf, p.delivered_len);
                    printf("\n");
                } else {
                    printf("more\n");
                }
            }
            /*
             * 收尾：把缓冲里可能还剩下的完整帧取出来。
             * 上限保护：若解析器有 bug 导致同一帧反复被交付，
             * 这里会一直转下去 —— 必须有上限，否则门禁会挂死而不是报错。
             */
            for (int guard = 0; guard < 64; ++guard) {
                mrpc_parse_result r = mrpc_frame_feed(&p, NULL, 0);
                if (r != MRPC_PARSE_OK) {
                    break;
                }
                printf("ok ");
                print_hex(p.buf, p.delivered_len);
                printf("\n");
            }
            /*
             * 输出残留的未处理字节。
             * 未处理区 = buf[delivered_len .. len)：正常路径下 delivered_len 为 0
             * （收尾循环最后一次 feed 非 OK，已交付区已被丢弃）。
             * 空残留在协议里写成 "rest"（不带尾随空格），两侧格式一致。
             */
            {
                size_t rest_len = p.len - p.delivered_len;
                const uint8_t *rest = p.buf + p.delivered_len;
                if (rest_len == 0) {
                    printf("rest\n");
                } else {
                    printf("rest ");
                    print_hex(rest, rest_len);
                    printf("\n");
                }
            }
            printf("end\n");
            fflush(stdout);

            free(stream);
            free(chunks);
            (void)stream_cap;
        } else if (strncmp(line, "end", 3) == 0) {
            /* 顶层 end：忽略 */
        }
        free(line);
    }
    return 0;
}
