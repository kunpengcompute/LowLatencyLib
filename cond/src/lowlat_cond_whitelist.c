/******************************************************************************
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * LowLatencyLib is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 ******************************************************************************/

#define _GNU_SOURCE
#include "lowlat_cond.h"

#ifdef LOWLAT_COND_THREAD_WHITELIST

static int whitelist_active = 0;
static int whitelist_count = 0;
static struct whitelist_entry *whitelist_hash = NULL;
char *whitelist_patterns[MAX_WHITELIST_PATTERNS];
int whitelist_pattern_count = 0;

static void whitelist_cleanup(char *env_copy)
{
    struct whitelist_entry *cur, *tmp;
    HASH_ITER(hh, whitelist_hash, cur, tmp) {
        HASH_DEL(whitelist_hash, cur);
        free(cur);
    }
    whitelist_hash = NULL;
    whitelist_count = 0;
    for (int i = 0; i < whitelist_pattern_count; i++) {
        free(whitelist_patterns[i]);
    }
    whitelist_pattern_count = 0;
    whitelist_active = 0;
    free(env_copy);
}

static int whitelist_add_token(char *token)
{
    /* 去除前导空格 */
    while (*token == ' ') token++;
    /* 去除尾部空格 */
    char *end = token + strlen(token) - 1;
    while (end > token && *end == ' ') end--;
    size_t name_len = (size_t)(end - token + 1);

    if (name_len >= MAX_THREAD_NAME)
        return 0;

    struct whitelist_entry *e = malloc(sizeof(*e));
    if (!e)
        return -1;

    memcpy(e->name, token, name_len);
    e->name[name_len] = '\0';

    if (strchr(e->name, '*') || strchr(e->name, '?')) {
        /* 通配符条目：加入数组，运行时通过 fnmatch 逐一匹配 */
        if (whitelist_pattern_count < MAX_WHITELIST_PATTERNS) {
            whitelist_patterns[whitelist_pattern_count++] = strdup(e->name);
        }
        free(e);
    } else {
        /* 精确条目：加入 uthash 哈希表，O(1) 查找 */
        HASH_ADD_STR(whitelist_hash, name, e);
        whitelist_count++;
    }
    return 0;
}

void init_whitelist(void)
{
    const char *env = getenv("LOWLAT_COND_WHITELIST");
    if (!env || !*env) {
        /* 未设置白名单，所有线程使用快速实现 */
        whitelist_count = 0;
        whitelist_active = 0;
        return;
    }

    char *env_copy = strdup(env);
    if (!env_copy) {
        whitelist_active = 0;
        whitelist_count = 0;
        return;
    }

    /* 预估最大条目数（逗号数+1） */
    int max_count = 1;
    for (const char *p = env; *p; p++) if (*p == ',') max_count++;

    whitelist_pattern_count = 0;

    char *token = strtok(env_copy, ",");
    while (token && whitelist_count < max_count) {
        if (whitelist_add_token(token) < 0) {
            whitelist_cleanup(env_copy);
            return;
        }
        token = strtok(NULL, ",");
    }

    free(env_copy);

    whitelist_active = (whitelist_count > 0 || whitelist_pattern_count > 0) ? 1 : 0;
}

int is_thread_in_whitelist(void)
{
    /* 白名单未激活，所有线程均使用快速实现 */
    if (!whitelist_active) {
        return 1;
    }

    /* __thread 缓存：每个线程仅首次调用时执行查找，后续零开销 */
    static __thread int cached_result = -1;
    if (cached_result != -1) {
        return cached_result;
    }

    /* 获取当前线程名称（最长 15 字符 + '\0'） */
    char thread_name[MAX_THREAD_NAME];
    if (pthread_getname_np(pthread_self(), thread_name, sizeof(thread_name)) != 0) {
        cached_result = 0;
        return 0;
    }

    /* 第一级：精确匹配，哈希表 O(1) 查找 */
    struct whitelist_entry *e;
    HASH_FIND_STR(whitelist_hash, thread_name, e);
    if (e != NULL) {
        cached_result = 1;
        return 1;
    }

    /* 第二级：通配符匹配，fnmatch O(n) 逐一匹配
     * 仅在线程首次调用时执行，不影响热路径性能 */
    for (int i = 0; i < whitelist_pattern_count; i++) {
        if (fnmatch(whitelist_patterns[i], thread_name, 0) == 0) {
            cached_result = 1;
            return 1;
        }
    }

    /* 两级匹配均未命中，缓存结果为 0 */
    cached_result = 0;
    return 0;
}

#endif /* LOWLAT_COND_THREAD_WHITELIST */