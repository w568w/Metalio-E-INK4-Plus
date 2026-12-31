#include "proxy_transport/http.h"
#include <esp_http_client.h>
#include <esp_transport.h>
#include <cerrno>
#include <climits>
#include <strings.h>

namespace proxy_transport {
namespace {
struct Transport {
    proxy_transport::Dialer& dialer;
    Response& response;
    bool secure;
    std::unique_ptr<proxy_transport::Stream> stream = nullptr;
    int error = 0;

    static Transport& Get(esp_transport_handle_t handle) {
        return *static_cast<Transport*>(esp_transport_get_context_data(handle));
    }
    int Result(int count) {
        if (count < 0) {
            error = count;
            errno = -count;
            return -1;
        }
        return count;
    }
    static int Connect(esp_transport_handle_t handle, const char* host, int port, int timeout_ms) {
        auto& self = Get(handle);
        if (!host || port <= 0 || port > 65535) {
            self.error = -EINVAL;
            errno = EINVAL;
            return -1;
        }
        // Stream 的绝对截止时间覆盖连接、TLS 和整段响应读取，不会在每次 read 时重置。
        auto connection = self.dialer.Dial({host, static_cast<uint16_t>(port)},
                                           proxy_transport::MonotonicMs() + timeout_ms);
        if (connection && self.secure)
            connection = proxy_transport::WrapTls(std::move(connection.stream), {host, true, {}});
        self.error = connection.error;
        self.stream = std::move(connection.stream);
        if (!self.stream) {
            errno = -self.error;
            return -1;
        }
        return 0;
    }
    static int Read(esp_transport_handle_t handle, char* data, int size, int) {
        auto& self = Get(handle);
        if (!self.stream)
            return self.Result(-ENOTCONN);
        if (self.response.error_code)
            return self.Result(-ECANCELED);
        const int count = self.stream->Read(data, size);
        // ESP transport distinguishes FIN (-1/ENOTCONN) from a read timeout (0).
        if (count == 0) {
            errno = ENOTCONN;
            return ERR_TCP_TRANSPORT_CONNECTION_CLOSED_BY_FIN;
        }
        return self.Result(count);
    }
    static int Write(esp_transport_handle_t handle, const char* data, int size, int) {
        auto& self = Get(handle);
        if (!self.stream)
            return self.Result(-ENOTCONN);
        return self.Result(self.stream->Write(data, size));
    }
    static int Close(esp_transport_handle_t handle) {
        Get(handle).stream.reset();
        return 0;
    }
    static esp_err_t Event(esp_http_client_event_t* event) {
        auto& self = *static_cast<Transport*>(event->user_data);
        if (event->event_id == HTTP_EVENT_ON_HEADER)
            self.response.headers.emplace_back(event->header_key, event->header_value);
        return ESP_OK;
    }
};
} // namespace
std::string Response::Header(const std::string& name) const {
    for (const auto& header : headers)
        if (strcasecmp(header.first.c_str(), name.c_str()) == 0)
            return header.second;
    return {};
}
Response Request(proxy_transport::Dialer& dialer, const std::string& method, const std::string& url,
                 const std::string& body, const std::vector<std::pair<std::string, std::string>>& headers,
                 size_t limit, int timeout_ms) {
    Response response;
    if ((url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) ||
        url.find_first_of("\r\n") != std::string::npos || url.find('\0') != std::string::npos ||
        body.size() > static_cast<size_t>(INT_MAX)) {
        response.error_code = -EINVAL;
        return response;
    }
    if (method != "GET" && method != "POST" && method != "PUT" && method != "DELETE") {
        response.error_code = -ENOTSUP;
        return response;
    }
    for (const auto& header : headers) {
        if (header.first.empty() || header.first.find_first_of("\r\n:") != std::string::npos ||
            header.first.find('\0') != std::string::npos ||
            header.second.find_first_of("\r\n") != std::string::npos ||
            header.second.find('\0') != std::string::npos) {
            response.error_code = -EINVAL;
            return response;
        }
    }
    Transport context{.dialer = dialer, .response = response,
                      .secure = url.rfind("https://", 0) == 0};
    auto transport = std::unique_ptr<esp_transport_item_t, decltype(&esp_transport_destroy)>(
        esp_transport_init(), esp_transport_destroy);
    if (!transport) {
        response.error_code = -ENOMEM;
        return response;
    }
    esp_transport_set_context_data(transport.get(), &context);
    esp_transport_set_func(transport.get(), Transport::Connect, Transport::Read, Transport::Write,
                           Transport::Close, nullptr, nullptr, nullptr);
    esp_http_client_config_t config{};
    config.url = url.c_str();
    config.transport = transport.get();
    config.method = method == "PUT" ? HTTP_METHOD_PUT
                    : method == "POST" ? HTTP_METHOD_POST
                    : method == "DELETE" ? HTTP_METHOD_DELETE : HTTP_METHOD_GET;
    config.timeout_ms = timeout_ms;
    config.disable_auto_redirect = true;
    config.event_handler = Transport::Event;
    config.user_data = &context;
    auto client = std::unique_ptr<esp_http_client, decltype(&esp_http_client_cleanup)>(
        esp_http_client_init(&config), esp_http_client_cleanup);
    if (!client) {
        response.error_code = -EIO;
        return response;
    }
    if (esp_http_client_set_header(client.get(), "Accept-Encoding", "identity") != ESP_OK ||
        esp_http_client_set_header(client.get(), "Connection", "close") != ESP_OK) {
        response.error_code = -ENOMEM;
        return response;
    }
    for (const auto& header : headers) {
        if (esp_http_client_set_header(client.get(), header.first.c_str(), header.second.c_str()) != ESP_OK) {
            response.error_code = -ENOMEM;
            return response;
        }
    }
    // 流式读写绕开 IDF 6.1 的 set_post_field 无 Content-Type 报错及 perform 遇 401 Bearer 中止。
    const int write_len = (method == "POST" || method == "PUT") ? static_cast<int>(body.size()) : 0;
    if (esp_http_client_open(client.get(), write_len) != ESP_OK ||
        (write_len && esp_http_client_write(client.get(), body.data(), write_len) != write_len)) {
        response.error_code = context.error ? context.error : -EPROTO;
        return response;
    }
    const int64_t content_length = esp_http_client_fetch_headers(client.get());
    response.status = esp_http_client_get_status_code(client.get());
    if (content_length < 0) {
        response.error_code = context.error ? context.error : -EPROTO;
        return response;
    }
    if (static_cast<uint64_t>(content_length) > limit) {
        response.error_code = -EMSGSIZE;
        return response;
    }
    char buffer[1024];
    int count = 0;
    while ((count = esp_http_client_read(client.get(), buffer, sizeof(buffer))) > 0) {
        if (static_cast<size_t>(count) > limit - response.body.size()) {
            response.error_code = -EMSGSIZE;
            return response;
        }
        response.body.append(buffer, static_cast<size_t>(count));
    }
    if (count < 0 || !esp_http_client_is_complete_data_received(client.get()))
        response.error_code = context.error ? context.error : -EPROTO;
    return response;
}
} // namespace proxy_transport
