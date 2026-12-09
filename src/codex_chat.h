#pragma once

#include <logonomic_cli_addon/adapter_runtime.h>

#include <memory>

namespace codex {

class Chat_provider
{
public:
    Chat_provider();
    ~Chat_provider();
    void handle(logonomic::cli_addon::Invocation_context& context);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace codex
