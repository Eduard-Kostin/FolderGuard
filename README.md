# FolderGuard — Системний моніторинг змін вмісту обраних папок

Курсовий проєкт із системного програмного забезпечення: драйвер фільтра файлової системи рівня ядра Windows (File System Minifilter, FltMgr) та графічний клієнт керування (DirectX 11 + Dear ImGui).

## Архітектура
- Shared/Shared.h — спільний протокол взаємодії User-Mode <-> Kernel-Mode (порт \FolderGuardPort, висота 370030, структури команд, статистики та записів подій).
- Shared/Driver.c та FolderGuardDriver/ — Minifilter драйвер ядра (.sys), перехоплення IRP_MJ_CREATE, IRP_MJ_WRITE, IRP_MJ_SET_INFORMATION (створення, зміна, перейменування, переміщення, видалення у Кошик).
- FolderGuardApp/DriverController.* — керування життєвим циклом драйвера через SCM (OpenSCManager / CreateService / StartService / ControlService / DeleteService), порт зв'язку FltMgr, визначення процесів за PID та трансляція NT <-> Win32 шляхів.
- FolderGuardApp/ReportExporter.* — експорт журналу подій та зведеної статистики у формати HTML, CSV та JSON.
- FolderGuardApp/Main.cpp — десктопний інтерфейс користувача (DirectX 11 + Dear ImGui): журнал у реальному часі, пошук і фільтри, інспектор деталей, аналітика та системний трей.

## Збірка (Visual Studio 2026 + WDK 10.0.28000)
1. Клонувати Dear ImGui у каталог ThirdParty:

    git clone --depth 1 https://github.com/ocornut/imgui.git ThirdParty/imgui

2. Відкрити FolderGuard.slnx у Visual Studio 2026 та зібрати Debug | x64 або Release | x64.
3. Запуск та тестування драйвера виконувати виключно у віртуальній машині з увімкненим bcdedit /set testsigning on.