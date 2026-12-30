#pragma once
#include <cstring>

#ifndef LANG_PICK_DEFINED
#define LANG_PICK_DEFINED
const char* LangCurrent();
inline const char* LangPick(const char* zh, const char* en) {
    const char* code = LangCurrent();
    return (code && std::strncmp(code, "zh", 2) == 0) ? zh : en;
}
#endif

#define LangString_LINUX_QUEUE_ERROR LangPick("无法创建输入队列", "Cannot create input queue")
#define LangString_LINUX_IMAGE_LINK LangPick("镜像", "Image")
#define LangString_LINUX_LATEST LangPick("最新输出", "Latest output")
#define LangString_LINUX_OLDEST LangPick("已到最早保留的输出", "Oldest retained output")
#define LangString_LINUX_HISTORY_FMT LangPick("历史输出：向上 %u 行", "History: %u lines above latest")
#define LangString_LINUX_TITLE LangPick("Linux", "Linux")
#define LangString_LINUX_LOADING LangPick("正在启动…", "Starting…")
#define LangString_LINUX_RUNNING LangPick("运行中", "Running")
#define LangString_LINUX_IMAGE_ERROR LangPick("无法打开镜像，请重新选择", "Cannot open image. Choose another.")
#define LangString_LINUX_MEMORY_ERROR LangPick("内存不足，需要连续 12 MiB PSRAM", "12 MiB contiguous PSRAM required")
#define LangString_LINUX_TASK_ERROR LangPick("无法创建模拟器任务", "Cannot create emulator task")
#define LangString_LINUX_POWERED_OFF LangPick("已结束", "Ended")
#define LangString_LINUX_RESTART LangPick("已结束（请求重启）", "Ended (restart requested)")
#define LangString_LINUX_CHOOSE LangPick("选择镜像", "Choose image")
#define LangString_LINUX_INTERRUPT LangPick("中断", "Interrupt")
#define LangString_LINUX_LIST_LOADING LangPick("正在读取镜像列表…", "Reading image list…")
#define LangString_LINUX_NO_IMAGES \
    LangPick("没有镜像。请将 RV32IMA Linux 裸 Image 文件放入 metalio/e-ink/linux/，再重新打开应用。", \
             "No images. Copy an RV32IMA Linux Image file into metalio/e-ink/linux/, then reopen this app.")
#define LangString_LINUX_LIST_ERROR LangPick("镜像目录读取失败，请检查 SD 卡", "Cannot read image directory. Check SD card.")
#define LangString_LINUX_AUTO_FAILED LangPick("上次的镜像启动失败，请重新选择", "Last image could not start. Choose another.")
#define LangString_LINUX_INPUT_FULL LangPick("输入队列已满，请稍后再次确认", "Input queue full. Confirm again shortly.")
#define LangString_LINUX_NOT_RUNNING LangPick("Linux 尚未运行", "Linux is not running yet")
#define LangString_LINUX_SD_BUSY LangPick("SD 卡暂不可用，请关闭 USB 传输", "SD unavailable. Turn off USB transfer.")
#define LangString_LINUX_IMAGE_SIZE_ERROR LangPick("镜像为空或超过虚拟机的内存上限", "Image is empty or exceeds guest memory")
#define LangString_LINUX_IMAGE_READ_ERROR LangPick("镜像读取不完整，请检查文件和 SD 卡", "Image read failed. Check file and SD card.")
