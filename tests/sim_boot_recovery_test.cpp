#include <algorithm>
#include <cassert>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <string>
#include <vector>

using esp_err_t = int;
using TickType_t = uint32_t;
constexpr int ESP_OK = 0, ESP_FAIL = 1;
constexpr uint32_t SIM_STARTUP_WAIT_MS = 8000UL;
#define pdMS_TO_TICKS(ms) (ms)

uint32_t fake_ticks = 0;
TickType_t xTaskGetTickCount() { return fake_ticks; }
void vTaskDelay(TickType_t ticks) { fake_ticks += ticks; }

std::string idf_util_trim_copy(const std::string& text)
{
    size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

struct IdfModemStatus {
    bool modemReady = false;
    int ceregStat = -1;
    std::string simState = "unknown";
    std::string cellIp;
};

struct IdfSimSettingsView {
    bool dataEnabled = false;
    bool roamingEnabled = false;
    std::string apn;
};

IdfModemStatus s_mock_status;
bool s_data_mode_retry_pending = false;
bool s_cgact_deactivate_detaches = false;
std::vector<std::string> logs;
std::vector<std::string> sent_commands;

void idf_log_line(const char* text) { logs.emplace_back(text); }
void idf_logf(const char* fmt, ...)
{
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    logs.emplace_back(buf);
}

IdfModemStatus idf_modem_get_status(void) { return s_mock_status; }
void set_status_cell_ip(const std::string& ip) { s_mock_status.cellIp = ip; }
bool sample_cell_ip_once(void) { return true; }
bool apn_valid_for_at(const std::string&) { return true; }

struct ScriptReply {
    std::string cmd;
    bool ok;
    std::string resp;
};
std::deque<ScriptReply> script;

bool send_ok(const char* cmd, uint32_t = 1000, std::string* out = nullptr)
{
    sent_commands.emplace_back(cmd);
    assert(!script.empty());
    ScriptReply r = script.front();
    script.pop_front();
    assert(r.cmd == cmd);
    if (out) *out = r.resp;
    return r.ok;
}

// @模组解析函数@

// 用受控桩验证 wait_sim_ready_at_startup 的等待/锁卡即停/软重置重读卡状态机。
std::deque<std::pair<bool, std::string>> unlock_script;
int unlock_calls = 0;

bool try_unlock_sim(bool)
{
    ++unlock_calls;
    assert(!unlock_script.empty());
    auto next = unlock_script.front();
    unlock_script.pop_front();
    s_mock_status.simState = next.second;
    return next.first;
}

// @启动恢复函数@

void reset_state()
{
    fake_ticks = 0;
    s_mock_status = IdfModemStatus{};
    s_data_mode_retry_pending = false;
    s_cgact_deactivate_detaches = false;
    logs.clear();
    sent_commands.clear();
    script.clear();
    unlock_script.clear();
    unlock_calls = 0;
}

void test_sim_state_and_cfun_parsing()
{
    assert(parse_sim_state_response(true, "\r\n+CPIN: READY\r\n\r\nOK\r\n") == "ready");
    assert(parse_sim_state_response(true, "+CPIN: SIM PIN\r\nOK") == "pin");
    assert(parse_sim_state_response(true, "+CPIN: SIM PUK\r\nOK") == "puk");
    assert(parse_sim_state_response(true, "+CPIN: SIM PIN2\r\nOK") == "other");
    // ML307A 启动过渡/缺卡响应不能落入 "other"(sim_locked) 导致热插拔误判和卡死。
    assert(parse_sim_state_response(true, "+CPIN: NOT READY\r\nOK") == "unknown");
    assert(parse_sim_state_response(true, "+CPIN: NOT INSERTED\r\nOK") == "absent");
    assert(parse_sim_state_response(true, "\r\nOK\r\n") == "unknown");
    assert(parse_sim_state_response(false, "+CME ERROR: 10") == "absent");
    assert(parse_sim_state_response(false, "+CME ERROR: SIM not inserted") == "absent");
    assert(parse_sim_state_response(false, "+CME ERROR: 14") == "unknown");
    assert(parse_sim_state_response(false, "") == "unknown");

    int fun = -1;
    assert(parse_cfun("\r\n+CFUN: 1\r\nOK\r\n", fun) && fun == 1);
    assert(parse_cfun("+CFUN: 4,0\r\nOK", fun) && fun == 4);
    assert(parse_cfun("+CFUN: 0\r\nOK", fun) && fun == 0);
    assert(!parse_cfun("\r\nOK\r\n", fun));
}

void test_ensure_full_functionality()
{
    reset_state();
    script = {{"AT+CFUN?", true, "+CFUN: 1\r\nOK"}};
    assert(ensure_modem_full_functionality());
    assert(sent_commands.size() == 1);

    reset_state();
    script = {
        {"AT+CFUN?", true, "+CFUN: 4\r\nOK"},
        {"AT+CFUN=1", true, "OK"},
    };
    assert(ensure_modem_full_functionality());
    assert(sent_commands.size() == 2);
    assert(sent_commands[1] == "AT+CFUN=1");
}

void test_startup_sim_wait_and_soft_reset()
{
    // 场景 1：SIM 初始化慢 2 秒(+CPIN: NOT READY -> READY)，窗口内自动就绪，不触发 CFUN=0->1。
    reset_state();
    script = {{"AT+CFUN?", true, "+CFUN: 1\r\nOK"}};
    unlock_script = {
        {false, "unknown"},
        {false, "unknown"},
        {true, "ready"},
    };
    assert(wait_sim_ready_at_startup(true));
    assert(unlock_calls == 3);
    assert(sent_commands.size() == 1);

    // 场景 2：冷启动一直未识别到 SIM，自动执行一次 CFUN=0->1 软件重读卡后成功恢复。
    reset_state();
    script = {
        {"AT+CFUN?", true, "+CFUN: 1\r\nOK"},
        {"AT+CFUN=0", true, "OK"},
        {"AT+CFUN=1", true, "OK"},
        {"ATE0", true, "OK"},
        {"AT+CMEE=1", true, "OK"},
    };
    for (int i = 0; i < 9; ++i) unlock_script.push_back({false, "absent"});
    unlock_script.push_back({true, "ready"});
    assert(wait_sim_ready_at_startup(true));
    assert(script.empty());
    assert(s_mock_status.simState == "ready");

    // 场景 3：PIN 锁卡必须立刻停止等待，绝不重复提交 PIN 或触发 CFUN=0->1。
    reset_state();
    script = {{"AT+CFUN?", true, "+CFUN: 1\r\nOK"}};
    unlock_script = {{false, "pin"}};
    assert(!wait_sim_ready_at_startup(true));
    assert(unlock_calls == 1);
    assert(sent_commands.size() == 1);
}

void test_cgact_deactivate_detach_guard()
{
    // 正常模组(ML307R)：CGACT=0,1 后 CEREG 仍为 1，不标记去附着、不发 CGATT=1。
    reset_state();
    s_mock_status.modemReady = true;
    IdfSimSettingsView cfg;
    cfg.dataEnabled = false;
    script = {
        {"AT+CGACT=0,1", true, "OK"},
        {"AT+CEREG?", true, "+CEREG: 2,1\r\nOK"},
    };
    assert(apply_configured_data_mode_once(cfg, 6000, 2500));
    assert(!s_cgact_deactivate_detaches);
    assert(script.empty());

    // 严格 3GPP 模组：CGACT=0,1 导致 CEREG 掉为 0 -> 标记跳过后续去激活并下发 CGATT=1 恢复附着。
    reset_state();
    s_mock_status.modemReady = true;
    s_data_mode_retry_pending = true;
    script = {
        {"AT+CGACT=0,1", true, "OK"},
        {"AT+CEREG?", true, "+CEREG: 2,0\r\nOK"},
        {"AT+CGATT=1", true, "OK"},
    };
    assert(apply_configured_data_mode_once(cfg, 6000, 2500));
    assert(s_cgact_deactivate_detaches);
    assert(!s_data_mode_retry_pending);
    assert(script.empty());

    // 后续再次调用直接跳过 AT+CGACT=0,1。
    sent_commands.clear();
    assert(apply_configured_data_mode_once(cfg, 6000, 2500));
    assert(sent_commands.empty());
}

int main()
{
    test_sim_state_and_cfun_parsing();
    test_ensure_full_functionality();
    test_startup_sim_wait_and_soft_reset();
    test_cgact_deactivate_detach_guard();
    std::cout << "SIM boot recovery regression tests passed\n";
}
