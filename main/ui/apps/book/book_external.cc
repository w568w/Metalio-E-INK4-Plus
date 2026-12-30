#include "book_external.h"
#include "ui/apps/book/book_nav.h"
#include "ui/apps/book/book_screen.h"
#include "ui/apps/book/book_screen_priv.h"
#include "ui/apps/book/reader/book_reader_body.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include <optional>
#include <utility>
#include <esp_log.h>

namespace {
BookBootResumeHandler s_boot_resume = nullptr;
std::optional<ReaderLaunch> s_staged_launch;

lv_obj_t* Create() {
    if (auto* waiting = BookWaitForCleanup("external_book_loading", VkKeyScreenDesc{Create}))
        return waiting;
    return CreateReaderScreen(Book_State().reader.launch.book);
}
lv_obj_t* CommitRequestedBook() {
    // ScreenNavigateReplace 不经过 navigation.prepare()；切章前先取消旧章节的后台任务。
    ReleaseReaderForSystemHome();
    if (s_staged_launch) {
        Book_State().reader.launch = std::move(*s_staged_launch);
        s_staged_launch.reset();
    }
    return Create();
}
} // namespace

void BookExternalOpen(ReaderLaunch next) {
    if (next.host_toc && !next.host_toc->Valid())
        ESP_LOGW("Book", "Invalid host TOC index %d; using document TOC", next.host_toc->index);
    const bool replacing = Book_State().reader.IsHostSession();
    s_staged_launch = std::move(next);
    if (replacing)
        ScreenNavigateReplace(CommitRequestedBook);
    else
        ScreenNavigateTo(CommitRequestedBook);
}
bool BookExternalIsActive() {
    return BookScreen::IsReadScreenActive() && Book_State().reader.HasHost();
}
void BookExternalClear() {
    s_staged_launch.reset();
    Book_State().reader.ClearHost();
}
lv_obj_t* BookExternalResume() {
    return Create();
}
void BookExternalSetBootResume(BookBootResumeHandler handler) {
    s_boot_resume = handler;
}
lv_obj_t* BookExternalTryBootResume(const std::string& path, const std::string& context) {
    return s_boot_resume ? s_boot_resume(path, context) : nullptr;
}
