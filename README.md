# DiskScope C++ (C++20)

Быстрый консольный анализатор диска для Windows (1,1 МБ, статический `.exe` без зависимостей).

## Быстрый запуск в терминале Windows

### В `cmd.exe` (например, через MeshCentral)
```cmd
curl.exe -fsSL -o "%TEMP%\DiskScope.exe" "https://github.com/Sokol549/diskscope/releases/latest/download/DiskScope.exe" && "%TEMP%\DiskScope.exe" C:\
```

### В PowerShell
```powershell
Invoke-WebRequest -UseBasicParsing "https://github.com/Sokol549/diskscope/releases/latest/download/DiskScope.exe" -OutFile "$env:TEMP\DiskScope.exe"; & "$env:TEMP\DiskScope.exe" C:\
```

*(Без аргумента `C:\` покажет список дисков и спросит путь.)*

## Особенности
- **Прямой Win32 `FindFirstFileExW` (`FindExInfoBasic` + `FIND_FIRST_EX_LARGE_FETCH`)** — пропускает генерацию 8.3 имён и читает каталоги крупным буфером ядра.
- **Динамическая многопоточная очередь папок** (до 16 потоков).
- **Плоское хранение узлов (`std::vector<Node>` + `uint32_t` индексы)** — минимум ОЗУ, без heap-аллокаций на каждый файл.
- **Без рекурсии** — нет риска переполнения стека.
- **Мгновенное обновление после удаления (`X`)** — вычитает размер из дерева в памяти без полного пересканирования диска.
- **Отрисовка без мерцания** (`\x1b[?1049h`, `\x1b[H`, `\x1b[K`).

## Управление
- `↑` / `↓` / `PgUp` / `PgDn` — навигация
- `Enter` / `→` — открыть папку или файл
- `Backspace` / `←` — назад
- `Space` — отметить несколько объектов
- `X` — удалить навсегда (с подтверждением `Y`)
- `B` — очистить корзину на всех дисках
- `R` — пересканировать
- `Q` — выход, `Esc` — отменить сканирование

## Сборка из исходников

```bash
# Linux -> Windows static exe (нужен mingw-w64-gcc)
./build-windows.sh

# Замер скорости на Linux
g++ -std=c++20 -O3 -Wall -Wextra -pthread main.cpp -o diskscope
./diskscope /path/to/dir --bench
```
