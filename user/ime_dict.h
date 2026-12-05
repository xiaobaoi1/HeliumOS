#ifndef USER_IME_DICT_H
#define USER_IME_DICT_H

/*
 * 拼音词库（由 Windows 中文输入法 ChsPinyin.lex 反编译生成）
 *
 * 词库数据存放在 SYS:/SYSTEM/CONFIG/IME.DAT，首次查询时按需 mmap，避免每个 TERM
 * 进程都加载约 12MB 的二进制块；
 * 共 526238 条“拼音 -> 词”记录，按拼音字典序排列，同音词按词频降序排列。
 *
 * 查询接口：ime_lookup_pinyin() 把与 py 完全匹配的候选词以 '\0' 分隔写入
 * 调用方缓冲区 out（最多 max 个，总容量 outsz 字节），返回候选个数。
 */

int ime_lookup_pinyin(const char *py, char *out, unsigned int outsz, int max);

/*
 * 前缀查询（自动补全）：返回所有以 prefix 开头的拼音对应词条，
 * 按补全后的拼音 A→Z 排序（同一拼音内保持词库顺序）。
 * skip 用于分页：跳过前 skip 个匹配记录。
 * 返回填充到 out 的候选个数（最多 max）。
 */
struct ime_candidate {
    const char *pinyin;       /* 指向词库内的补全拼音（非 NUL 结尾） */
    unsigned int pinyin_len;
    const char *word;         /* 指向词库内的 UTF-8 词 */
    unsigned int word_len;
};

int ime_lookup_prefix(const char *prefix, struct ime_candidate *out,
                      int max, int skip);

/* 词库总条数 */
unsigned int ime_dict_count(void);

#endif
