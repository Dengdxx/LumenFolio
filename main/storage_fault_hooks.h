#pragma once

#ifdef LUMEN_STORAGE_HOST_TEST
/**
 * @brief 主机故障注入构建的断电/错误注入点；固件构建不链接此符号。
 *
 * 测试实现可在指定点抛出异常模拟断电，普通固件编译时宏展开为空操作。
 */
extern "C" void hostStorageFaultPoint(const char *point);
#define LUMEN_STORAGE_FAULT_POINT(point) hostStorageFaultPoint(point)

/** @brief 测试实现返回 true 时模拟可恢复 I/O 失败；固件编译恒为 false。 */
extern "C" bool hostStorageFailPoint(const char *point);
#define LUMEN_STORAGE_FAIL_POINT(point) hostStorageFailPoint(point)
#else
#define LUMEN_STORAGE_FAULT_POINT(point) ((void)0)
#define LUMEN_STORAGE_FAIL_POINT(point) false
#endif
