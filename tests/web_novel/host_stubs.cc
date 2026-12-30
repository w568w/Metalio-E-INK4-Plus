#include "boards/common/storage/sd_access.h"
#include "proxy_transport/transport.h"
#include <memory>

const char* g_test_lang = "en-US";
const char* LangCurrent() { return g_test_lang; }
const char* LangString_COMMON_MEMORY_RETRY = "Not enough memory";

SdAccessTransaction::SdAccessTransaction() : admitted_(true) {}
SdAccessTransaction::~SdAccessTransaction() {}

namespace proxy_transport {
namespace {
struct StubDialer : Dialer {
    Connection Dial(const Endpoint&, int64_t) override { return {nullptr, -ENOSYS}; }
};
} // namespace
std::unique_ptr<Dialer> MakeDirectDialer() { return std::make_unique<StubDialer>(); }
std::unique_ptr<Dialer> MakeTrojanDialer(TrojanOptions, std::unique_ptr<Dialer>) {
    return std::make_unique<StubDialer>();
}
} // namespace proxy_transport
