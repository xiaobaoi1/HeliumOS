#ifndef USER_IME_DICT_H
#define USER_IME_DICT_H

/*
 * 拼音词库（由 Windows 中文输入法 ChsPinyin.lex 反编译生成）
 *
 * 词库数据存放在 SYS:/IME.DAT，首次查询时按需 mmap，避免每个 TERM
 * 进程都加载约 12MB 的二进制块；
 * 共 526238 条“拼音 -> 词”记录，按拼音字典序排列，同音词按词频降序排列。
 *
 * 查询接口：ime_lookup_pinyin() 把与 py 完全匹配的候选词以 '\0' 分隔写入
 * 调用方缓冲区 out（最多 max 个，总容量 outsz 字节），返回候选个数。
 */

int ime_lookup_pinyin(const char *py, char *out, unsigned int outsz, int max);

/* 词库总条数 */
unsigned int ime_dict_count(void);

#endif
