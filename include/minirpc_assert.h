/*
 * minirpc - 编译期断言
 *
 * 架构设计文档承诺「布局一致性靠编译期 static_assert + 启动握手协商哈希兜底」，
 * 但此前全仓没有一处编译期断言。本头文件提供统一的宏封装，让同一份断言
 * 能在下列工具链上编译通过：
 *
 *   - C11 及以上（含 gcc/clang 的 C11 模式）：_Static_assert
 *   - C++11 及以上：static_assert
 *   - C99（宿主 gcc 默认 -std=c99、MSVC 传统 C 模式）：退化到
 *     「负数组长度 typedef」技巧，编译期同样会报错
 *
 * 用法：MRPC_STATIC_ASSERT(条件, "说明");
 */

#ifndef MINIRPC_ASSERT_H
#define MINIRPC_ASSERT_H

/* 两级宏拼接：保证同一行多次使用不重名，且 __LINE__ 能正常展开 */
#define MRPC_STATIC_ASSERT_JOIN_(a, b) a##b
#define MRPC_STATIC_ASSERT_JOIN(a, b) MRPC_STATIC_ASSERT_JOIN_(a, b)

#if defined(__cplusplus) && (__cplusplus >= 201103L)
#define MRPC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
#define MRPC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
/* C99 兜底：条件为假时数组长度为 -1，编译期报错 */
#define MRPC_STATIC_ASSERT(cond, msg)                                                  \
    typedef char MRPC_STATIC_ASSERT_JOIN(mrpc_static_assert_, __LINE__)[(cond) ? 1 : -1]
#endif

#endif /* MINIRPC_ASSERT_H */
