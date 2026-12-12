#ifndef MCP_TOOLS_H
#define MCP_TOOLS_H

#include <esp_err.h>
#include <cstddef>
#include <string>

namespace McpTools {

inline constexpr std::size_t kTavilyApiKeyMaxLength = 128;
inline constexpr std::size_t kBochaApiKeyMaxLength = 128;
inline constexpr std::size_t kDeepSeekApiKeyMaxLength = 128;

bool HasTavilyApiKey();
esp_err_t SaveTavilyApiKey(const std::string& key);

bool HasBochaApiKey();
esp_err_t SaveBochaApiKey(const std::string& key);

bool HasDeepSeekApiKey();
esp_err_t SaveDeepSeekApiKey(const std::string& key);

// 是否配置了任意一个联网搜索服务商（优先级 DeepSeek > 博查 > Tavily）。
bool HasWebSearchProvider();

}  // namespace McpTools

#endif  // MCP_TOOLS_H