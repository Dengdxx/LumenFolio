#pragma once

/**
 * @file key_self_test.h
 * @brief 上电只打印三个按键 GPIO 电平变化的硬件自检入口。
 */

/** @brief 轮询三个按键并打印真实按下/释放的 GPIO。不返回。 */
[[noreturn]] void key_self_test_run();
