#pragma once

#include "server/config.h"
#include "server/service.h"

#include <memory>
#include <string>

namespace dockbase::server {

class HttpApi {
  public:
    HttpApi(RecordService &service, const ServerConfig &config);
    ~HttpApi();
    HttpApi(const HttpApi &) = delete;
    HttpApi &operator=(const HttpApi &) = delete;

    [[nodiscard]] bool bind();
    [[nodiscard]] int bind_to_any_port(const std::string &address);
    [[nodiscard]] bool listen_after_bind();
    void stop() noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dockbase::server
