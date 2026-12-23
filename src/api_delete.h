// Volundex - Admin mode and deleting over the HTTP API (see delete.h)
// SPDX-License-Identifier: Apache-2.0
//
//   GET  /api/v1/admin/mode           is it on; without its token it is turned off
//   POST /api/v1/admin/mode           {"enable": true|false}
//   POST /api/v1/admin/recycle-bin    shows the Recycle Bin in Explorer
//   POST /api/v1/delete/preview       what would happen; changes nothing
//   POST /api/v1/delete               carries out a preview, always as a job (202)
//   GET  /api/v1/delete/<id>          how far it is, and the result
//   POST /api/v1/delete/<id>/cancel
//
// A request names items by their number in a finished scan, never by path. All
// but the last two need the header X-Volundex-Admin next to the access token.
#pragma once
#include "delete.h"
#include "http.h"
#include <functional>
#include <memory>
#include <string>

namespace volundex {

// What tests put in place of the real thing.
struct DeleteSeams {
#if defined(_WIN32)
    del::ShellOps shell;
#endif
    del::Limits limits;
    std::function<uint64_t()> clock;
};

class DeleteApi {
public:
    DeleteApi(const del::Gate& gate, const std::string& token, std::shared_ptr<DeleteSeams> seams);
    ~DeleteApi();
    using Wrap = std::function<HttpServer::Handler(HttpServer::Handler)>;
    void register_routes(HttpServer& srv, const Wrap& auth, const std::shared_ptr<DeleteApi>& self);
    void meta(Json& j);                              // "admin": {...}
    bool busy_in(const std::wstring& path);          // is a delete running in, below or above it
    void stop(unsigned wait_ms);                     // cancels, and waits a moment for the end
private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace volundex
