#pragma once

#include "platform.h"

namespace slurm {

std::vector<Server> importXshellSessions(HINSTANCE instance, HWND owner, const std::vector<Server>& current);
std::wstring buildWinScpUrl(const Server& server, std::wstring_view workDir);
std::wstring shellSingleQuote(std::wstring_view text);
std::wstring openInWinScp(const Server& server, std::wstring_view workDir);
std::wstring openInXshell(const Server& server, std::wstring_view workDir);

} // namespace slurm
