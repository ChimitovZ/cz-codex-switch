# CZ Codex Switch

Переключатель аккаунтов ChatGPT для Codex на Windows 10/11 x64. Показывает остаток лимитов и время до сброса за 5 часов и неделю. Локальная история Codex общая для всех аккаунтов.

**[Скачать CzCodexSwitch.exe](https://github.com/ChimitovZ/cz-codex-switch/releases/latest/download/CzCodexSwitch.exe)** · один EXE без установки.

<img src="docs/screenshot.png" width="684" alt="Окно CZ Codex Switch с остатком лимитов на 5 часов и неделю">

## Как пользоваться

1. Запустите EXE и нажмите **Сохранить текущий** или **Добавить аккаунт…**. Для входа через браузер нужен установленный Codex CLI.
2. Выберите профиль и нажмите **Переключить**.

Утилита использует файловое хранилище Codex. Если тип хранилища задан в конфигурации, укажите `cli_auth_credentials_store = "file"`. Сохранённые профили защищены Windows DPAPI. Обновления доступны по кнопке **Обновить программу**.

## Сборка

С [Zig 0.15.2](https://ziglang.org/download/) в PATH выполните в PowerShell

```powershell
.\build.ps1 -Test
```

Готовый EXE появится в папке `build`.
