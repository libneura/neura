#pragma once

#ifdef __linux__

#include "server/http_writer_mailbox.hpp"

namespace neura::server {

// Test/embedding responder for the proven bodyless App profile only. It
// owns the writer until return. It is not installed by neura-server-host.
inline void serve_bodyless_mailbox(const std::shared_ptr<HttpWriterMailbox>& box, nvm::ServerRequest request,
                                   const http::RequestHead& head, http::ResponseWriter& writer,
                                   http::ConnectionClock::time_point wire_deadline,
                                   const std::function<bool()>& disconnected = {}) {
    using Result = HttpWriterMailbox::Result;
    const auto write = [&writer](http::BufferedResponse reply) {
        if (writer.start(reply.status, reply.headers, reply.body.size()) != http::StreamStatus::Ready) return;
        if (!reply.body.empty() && writer.write(reply.body) != http::StreamStatus::Ready) return;
        (void)writer.finish();
    };
    const auto error = [&](int status) {
        http::BufferedResponse reply;
        reply.status = status;
        reply.headers = {{"Cache-Control", "no-store"}};
        if (status == 503) reply.headers.push_back({"Retry-After", "1"});
        write(std::move(reply));
    };
    if ((head.framing != http::BodyFraming::None &&
         !(head.framing == http::BodyFraming::ContentLength && head.content_length == 0)) ||
        head.expect_continue || !BodylessAppExchange::supported(request, /*timed=*/true)) {
        error(501);
        return;
    }
    const auto admission = box->prepare(std::move(request), wire_deadline - http::host_deadline_margin);
    if (!admission.key) {
        error(admission.refusal == Result::Timeout ? 504 : 503);
        return;
    }
    const auto key = *admission.key;
    struct Release {
        HttpWriterMailbox& box;
        HttpWriterMailbox::Key key;
        http::ResponseWriter& writer;
        ~Release() {
            writer.on_cancel({});
            box.detach(key);
        }
    } release{*box, key, writer};
    writer.on_cancel([weak = std::weak_ptr(box), key] {
        if (auto owner = weak.lock()) owner->cancel(key);
    });
    box->publish(key);
    auto delivery = box->wait(key, disconnected);
    if (!delivery) return;
    if (disconnected && disconnected()) box->cancel(key);
    const auto decision = box->commit_writer(key, delivery->result);
    if (!decision) return;
    switch (*decision) {
    case Result::Response: write(std::move(delivery->response)); break;
    case Result::Timeout: error(504); break;
    case Result::Unavailable: error(503); break;
    case Result::WorkerFailed: error(502); break;
    case Result::Disconnected: break;
    }
}

} // namespace neura::server

#endif // __linux__
