#ifndef NETEASE_COOKIE_IMPORT_H
#define NETEASE_COOKIE_IMPORT_H

#include <string>

// 兜底登录通道：网易云已经封了扫码换 cookie 的接口（8821），
// 所以让同局域网里的电脑把浏览器 cookie 推给设备。
// 电脑端每 1 秒向 255.255.255.255:8765 广播 "XIAOZHI_COOKIE <端口>"，
// 设备收到后向该电脑 GET /netease_cookie.txt，取回 MUSIC_U 并校验、写 NVS。
namespace netease_import {

// 监听广播并导入 cookie。成功返回 true；失败时把原因写进 error。
bool ImportCookie(std::string* error, int timeout_ms = 12000);

// 从同一个推送器取联网搜索密钥（GET /search_key.txt，内容 "bocha:sk-xxx" 或 "tavily:tvly-xxx"，
// 裸密钥按前缀猜测、默认博查），保存后 self.web.search 立即可用。
bool ImportSearchKey(std::string* error, int timeout_ms = 8000);

// 开机兜底：本地没有 cookie 时，等网络就绪后在后台找一次电脑，自动导入。
// 只在本机还没有 cookie 时才动，已经在用旧 cookie 的设备不会被覆盖。
void StartLanAutoImport();

}  // namespace netease_import

#endif  // NETEASE_COOKIE_IMPORT_H