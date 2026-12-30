# spec client: Windows x64

Сборка выполняется отдельно от Linux: `build-win64`. Нужны CMake, Ninja,
компиляторы `x86_64-w64-mingw32-gcc/g++`, Python с Pillow и Rust со стандартной
библиотекой `x86_64-pc-windows-gnu`, совпадающей с версией `rustc`.
Windows-библиотеки берутся из имеющегося подмодуля `ddnet-libs`.

```sh
python3 scripts/generate_spec_icon.py
cmake -S . -B build-win64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw64.toolchain \
  -DCMAKE_BUILD_TYPE=Release -DPREFER_BUNDLED_LIBS=ON \
  -DCLIENT=ON -DSERVER=OFF -DTOOLS=OFF -DDOWNLOAD_GTEST=OFF -DVULKAN=ON
env CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=x86_64-w64-mingw32-gcc \
  CC_x86_64_pc_windows_gnu=x86_64-w64-mingw32-gcc \
  CXX_x86_64_pc_windows_gnu=x86_64-w64-mingw32-g++ \
  AR_x86_64_pc_windows_gnu=x86_64-w64-mingw32-ar \
  CARGO_BUILD_JOBS=1 \
  cmake --build build-win64 --target game-client -j1
python3 scripts/test_spec_branding.py
python3 scripts/test_package_spec_windows.py
python3 scripts/package_spec_windows.py \
  --build build-win64 --output dist/spec-client-4.0-win64.zip
```

`package_spec_windows.py` проверяет архитектуру PE, рекурсивно собирает все
импортируемые сторонние DLL, проверяет актуальность ресурсов и целостность ZIP.
Внутрь входят свежий переносной профиль с русским языком, файл запуска,
манифест SHA-256 и лицензии. Пользовательский профиль сборщика не читается.
Существующий архив не перезаписывается.

После распаковки запускается `Start spec client.bat` или `DDNet.exe`.
**Insert** открывает меню функций. Настройки сохраняются в `user` рядом с
клиентом, не в профиле другого DDNet. Для изменения языка используется
**Информация → Язык**.

Вариант MinGW сохраняет существующее ограничение проекта: встроенная запись
видео отключена. OpenGL и Vulkan включены; драйвер GPU устанавливается в системе.
Проверка запуска через Wine не заменяет проверку на настоящей Windows.
