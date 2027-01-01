#pragma once

/** FatFS 主机测试最小桩：TXT GBK 转码降级为 ASCII 直通。 */

typedef unsigned short WCHAR;

static inline WCHAR ff_oem2uni(WCHAR oem, int cp) {
    (void)cp;
    if (oem < 0x80) {
        return oem;
    }
    return 0;
}
