#include "book_external.h"
#include "ui/apps/book/book_nav.h"
#include "ui/apps/book/book_screen_priv.h"
#include "ui/apps/book/reader/book_reader_body.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include <utility>
#include <vector>
#include <esp_log.h>

namespace {
std::vector<BookBootResumeHandler>& BootResumeHandlers() {
    static std::vector<BookBootResumeHandler> handlers;
    return handlers;
}
lv_obj_t* Create() {
    if (auto* waiting = BookWaitForCleanup("external_book_loading", VkKeyScreenDesc{Create}))
        return waiting;
    return CreateReaderScreen(Book_State().reader.launch.book);
}
lv_obj_t* CommitRequestedBook() {
    auto& reader = Book_State().reader;
    reader.launch = std::move(reader.pending_launch);
    return Create();
}
} // namespace
void BookExternalOpen(ReaderLaunch next) {
    if (next.host_toc && !next.host_toc->Valid())
        ESP_LOGW("Book", "Invalid host TOC index %d; using document TOC", next.host_toc->index);
    auto& reader = Book_State().reader;
    const bool replacing = reader.IsHostSession();
    reader.pending_launch = std::move(next);
    if (replacing)
        ScreenNavigateReplace(CommitRequestedBook);
    else
        ScreenNavigateTo(CommitRequestedBook);
}
lv_obj_t* BookExternalResume() {
    return Create();
}
void BookExternalClearPending() {
    Book_State().reader.pending_launch = {};
}
void BookExternalRegisterBootResume(BookBootResumeHandler handler) {
    if (handler)
        BootResumeHandlers().push_back(handler);
}
lv_obj_t* BookExternalTryBootResume(const std::string& path, const std::string& context) {
    for (auto* handler : BootResumeHandlers()) {
        if (auto* screen = handler(path, context))
            return screen;
    }
    return nullptr;
}
