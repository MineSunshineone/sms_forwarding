#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

// 收件箱处理状态(持久化在 smsdata blob 的第 2 字节，兼容旧版 0=未转发 / 1=已转发)
enum IdfInboxStatus : uint8_t {
    IDF_INBOX_PENDING   = 0,  // 待转发（设备重启后自动重新入队）
    IDF_INBOX_FORWARDED = 1,  // 已转发成功
    IDF_INBOX_DROPPED   = 2,  // 命中转发规则已丢弃
    IDF_INBOX_FAILED    = 3,  // 投递失败或无有效目标（不自动重发，可手动重发）
};

struct IdfInboxEntry {
    uint32_t id = 0;
    uint32_t recvEpoch = 0;
    std::string sender;
    std::string ts;
    std::string text;
    bool forwarded = false;
    IdfInboxStatus status = IDF_INBOX_PENDING;
};

struct IdfSentEntry {
    uint32_t id = 0;
    uint32_t sentEpoch = 0;
    std::string target;
    std::string text;
    bool ok = false;
};

void idf_inbox_init(void);
uint32_t idf_inbox_add(const char* sender, const char* text, const char* ts);
void idf_inbox_set_status(uint32_t id, IdfInboxStatus status);
void idf_inbox_mark_forwarded(uint32_t id);
// 投递最终失败时把条目设为失败态，让用户能在收件箱看到并手动重发，同时避免重启后无限重发
void idf_inbox_set_forwarded(uint32_t id, bool forwarded);
size_t idf_inbox_count(void);
bool idf_inbox_get_by_id(uint32_t id, IdfInboxEntry& out);
bool idf_inbox_delete(uint32_t id);
// 按 id 升序返回全部未删除且处于待转发态的条目，供开机续传
std::vector<IdfInboxEntry> idf_inbox_list_pending(void);

void idf_sent_add(const char* target, const char* text, bool ok);
bool idf_sent_delete(uint32_t id);

std::string idf_inbox_json(bool sent_box, int limit);
