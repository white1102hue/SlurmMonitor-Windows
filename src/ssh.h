#pragma once

#include "platform.h"

namespace slurm {

struct SshReply {
    std::string output;
    std::wstring error;
    bool stopped = false;
};

class SshSession {
public:
    SshReply collect(const Server& server, std::string_view script, HANDLE stop, DWORD timeout = 20000);
    bool connected() const { return static_cast<bool>(process_); }
    void disconnect();

private:
    friend std::wstring trustServer(const Server&, HANDLE);

    std::wstring start(const Server& server, bool verify);
    SshReply read(std::string_view marker, DWORD timeout, HANDLE stop);
    SshReply fail(std::string output, bool timeout);

    Handle job_;
    Handle process_;
    Handle stdin_;
    Handle stdout_;
    Handle readReady_;
};

std::wstring stagePrivateKey(const Server& server, std::wstring& stagedPath);
std::wstring trustServer(const Server& server, HANDLE stop);

} // namespace slurm
