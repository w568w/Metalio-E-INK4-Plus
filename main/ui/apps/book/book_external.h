#pragma once
#include "reader/book_reader_hooks.h"
#include <lvgl.h>
#include <string>

using BookBootResumeHandler = lv_obj_t* (*)(const std::string& path, const std::string& context);

// 为提供 SD 卡书籍文件的应用接入原生阅读器；仅限 UI 任务调用。
void BookExternalOpen(ReaderLaunch request);
bool BookExternalIsActive();
void BookExternalClear();
lv_obj_t* BookExternalResume();
void BookExternalSetBootResume(BookBootResumeHandler handler);
lv_obj_t* BookExternalTryBootResume(const std::string& path, const std::string& context);
