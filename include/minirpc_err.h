/*
 * minirpc - 错误码
 *
 * 单独成文件：传输层（minirpc_link.h）与核心运行时（minirpc.h）都要用，
 * 而后者依赖前者，因此错误码不能放在 minirpc.h 里。
 */

#ifndef MINIRPC_ERR_H
#define MINIRPC_ERR_H

/* 错误码 */
#define MRPC_OK 0
#define MRPC_ERR_UNKNOWN_METHOD (-1)
#define MRPC_ERR_DECODE (-2)
#define MRPC_ERR_ENCODE (-3)
#define MRPC_ERR_NO_SPACE (-4)
#define MRPC_ERR_TIMEOUT (-5)
#define MRPC_ERR_IMPL (-6)
#define MRPC_ERR_BAD_FRAME (-7)
#define MRPC_ERR_DISPATCH (-8)

#endif /* MINIRPC_ERR_H */
