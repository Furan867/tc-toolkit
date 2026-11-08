/* 注入/远端初始化测试用的最小目标进程：不碰游戏、不碰用户程序，活几秒就退出。
 *
 * 只给 `tc_loader --exe` 的端到端冒烟用：验证 CreateProcess(SUSPENDED) → 注入 →
 * 远端 agent_start → ResumeThread 这条链。不要拿 Notepad/浏览器等用户进程做目标。
 *
 * 用 WinMain（GUI 子系统）而不是 main：从 Start-Process / 资源管理器启动时也不弹控制台。
 */
#include <windows.h>

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line, int show) {
    (void)instance;
    (void)previous;
    (void)command_line;
    (void)show;
    Sleep(5000);
    return 0;
}
