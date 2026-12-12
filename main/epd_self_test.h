#pragma once

/**
 * @file epd_self_test.h
 * @brief 上电即刷屏的 EPD 硬件自检入口，仅在 LUMEN_EPD_SELF_TEST 构建中调用。
 */

/** @brief 上电自检：全屏绿、六色条，然后保持不睡。不返回。 */
[[noreturn]] void epd_self_test_run();
