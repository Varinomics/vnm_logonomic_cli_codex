#pragma once

#include <logonomic_cli_addon/adapter_runtime.h>

#include <memory>

namespace vnm::filesystem_observation { class Service; }

namespace codex {

class Chat_provider
{
public:
    explicit Chat_provider(std::shared_ptr<vnm::filesystem_observation::Service> service);
    ~Chat_provider();
    void handle(logonomic::cli_addon::Invocation_context& context);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace codex
