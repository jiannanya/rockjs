#include "runtime/host_process.hpp"
#include "runtime/host_text.hpp"
#include "vm/machine.hpp"
#include <charconv>
#include <cstring>

namespace rockjs {
namespace {
struct Response {
    int status = 0;
    std::string_view headers;
    std::string_view body;
};

std::optional<Response> parseResponse(std::string_view transfer) {
    const auto statusEnd = transfer.find('\n');
    if (statusEnd == transfer.npos)
        return {};
    Response response;
    const auto statusLine = transfer.substr(0, statusEnd);
    if (statusLine.starts_with("HTTP/")) {
        const auto split = statusLine.find(' ');
        if (split != statusLine.npos) {
            const auto code = statusLine.find_first_not_of(' ', split);
            if (code != statusLine.npos)
                std::from_chars(statusLine.data() + code, statusLine.data() + statusLine.size(), response.status);
        }
    }

    transfer.remove_prefix(statusEnd + 1);
    for (size_t start = 0;;) {
        const auto end = transfer.find('\n', start);
        if (end == transfer.npos)
            return {};
        const auto line = transfer.substr(start, end - start);
        if (line.empty() || line == "\r") {
            response.headers = transfer.substr(0, start);
            response.body = transfer.substr(end + 1);
            return response;
        }
        start = end + 1;
    }
}
} // namespace

Value Machine::hostUrlGet(std::span<const Value> args) {
    auto url = key(args.empty() ? Value{} : args.front());
    bool binary = false, full = false;
    if (args.size() >= 2) {
        binary = truth(get(args[1], "binary"));
        full = truth(get(args[1], "full"));
    }
    auto transfer = captureHostCommand({"curl", "--silent", "--include", "--url", std::move(url)});
    const auto response = transfer ? parseResponse(*transfer) : std::nullopt;
    if (!full && (!response || response->status < 200 || response->status >= 300))
        return Value::null();

    Value content = Value::null();
    if (response) {
        if (binary) {
            globalInitializers.load(IntrinsicFamily::Binary);
            std::vector<std::byte> bytes(response->body.size());
            if (!bytes.empty())
                std::memcpy(bytes.data(), response->body.data(), bytes.size());
            content = obj(createBuffer(std::move(bytes)));
        } else
            content = string(decodeHostText(response->body));
    }
    if (!full)
        return content;

    auto *result = plain(objectProto);
    result->define("response", content);
    if (response) {
        result->define("responseHeaders", string(decodeHostText(response->headers)));
        result->define("status", Value::number(response->status));
    }
    return obj(result);
}
} // namespace rockjs
