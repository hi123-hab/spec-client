# spec client 4.0

Клиент на базе DDNet с русским интерфейсом, Helpers, Bodyguard, Avoid и TAS.

## Запуск

Скачайте архив для своей системы в [релизе v4.0.0](https://github.com/hi123-hab/spec-client/releases/tag/v4.0.0) и полностью распакуйте его в папку с правом записи.

* **Linux x86_64**: `./spec-client`. Требуются glibc 2.44 или новее и драйвер OpenGL/Vulkan.
* **Windows x64**: `Start spec client.bat` или `DDNet.exe`. Сборка MinGW без встроенной записи видео, проверена под Wine.

**Insert** открывает меню функций. Переносной профиль сохраняется в `user`. Команды `kx_*` и пути сохранений совместимы с предыдущими версиями.

## Сборка

```sh
git clone --recurse-submodules https://github.com/hi123-hab/spec-client.git
cd spec-client
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target game-client -j2
```

Для архива исходников отдельно загрузите [ddnet-libs](https://github.com/ddnet/ddnet-libs) в каталог `ddnet-libs` на ревизии из `source-manifest.json`.

[Зависимости](docs/BUILDING.md) · [Windows](docs/BUILDING-WINDOWS-SPEC.md) · [Меню](docs/SPEC_CLIENT_UI.md) · [Helpers](docs/HELPERS.md) · [Bodyguard](docs/BODYGUARD.md) · [Avoid](docs/AVOID_PERFORMANCE.md) · [TAS](docs/TAS_REPLAY.md)

Основано на DDNet, Teeworlds, TClient и BestClient. См. [исходный README](README.upstream.md), [LICENSE](LICENSE), [license.txt](license.txt) и лицензии ресурсов.
