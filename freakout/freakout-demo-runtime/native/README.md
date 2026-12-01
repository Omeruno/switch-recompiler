# FreakOut Native Demo 1.1.0

## Диагностическая сборка Steam

Из каталога `freakout-demo-runtime`:

```sh
python native/generate.py /path/to/steam/FreakOut.exe /path/to/pcrecomp /path/to/steam --edition steam
python native/generate_gpu.py /path/to/steam native/generated-steam/gpu_shaders.inc
make -C native EDITION=steam
```

`FreakOutSteamDiagnostic.nro` использует проверенные модули Steam и читает ресурсы из
`switch/FreakOutNative/FreakOut Extreme Freeride/` или `switch/FreakOutSteam/`.
Журнал этой сборки находится в `switch/FreakOutSteam/diagnostic-0.1.6.log`. Удержание L при
старте выбирает CPU для сравнения с deko3d. Генератор записывает чистый запуск
до кадра 540. Если в каталоге игры есть `Data/User/profile.pro`, он объединяет
эту трассу с прогоном сохранённого профиля до кадра 665, включая направления и возврат в меню.
Обработчик меню включает оба диспетчера клавиш сборки Steam. Для персонажа используются
деформированные движком вершины и матрицы из соответствующего пути Steam.

Нативный рантайм выполняет заранее перекомпилированный код Windows-демо. В тесте на Linux оригинальная игра прошла Loading и отрисовала экран выбора языка на кадре №142. После подтверждения оригинальная игра перешла на экран «Please Press Enter to Continue», его кадр снят на №166. Второе подтверждение запустило загрузку 3D-ресурсов и открыло экран Create New Profile на кадре №286. Из рабочего набора D3D9 используются игровые текстуры, вершины, индексы и команды отрисовки. Вступительные ролики пропускаются.

Код выбора языка теперь включает английский, немецкий, итальянский, французский и испанский варианты. В тесте каждый язык открыл локализованный экран создания профиля. Нажатие кнопок при второй загрузке проходит через оригинальный обработчик экрана Loading.

## Установка на SD-карту

Распакуй `switch/` в корень карты. Положи файлы установленной **Windows-демки** в `switch/FreakOutNative/demo/`. Для запуска нужны `FreakOut.exe`, `msvcp71.dll`, `msvcr71.dll`, `Data2.bnd`, `filemap.txt` и каталог `Data` вместе с `Common/Shaders` и `Common/Sound`.

[Windows-демоверсия Freak Out: Extreme Freeride](https://www.gamepressure.com/download/freak-out-extreme-freeride-demo/z33880)

Запусти FreakOut Native Demo в Homebrew Menu. Крестовина и левый стик отправляют стрелки, A подтверждает, B отправляет Escape, X и ZR отправляют пробел для прыжка. Одновременное нажатие минуса и плюса завершает сессию. Отчёт сохраняется в `switch/FreakOutNative/boot.log`.

В тестовом рантайме проверены выбор языка, переход через титульный экран, создание профиля и живое главное меню. После выбора Done оригинальная игра записала 31 238 байт в `Data/User/profile.pro`. При повторном запуске выбор сохранённого USER 1 снова открывает главное меню. Кадр №420 содержит 102 оригинальных вызова отрисовки. В нём видны комната, камин и анимированная модель персонажа в кресле.

На Switch по умолчанию используется вывод deko3d в 1280×720. Оригинальная сцена 4:3 занимает центральную область 960×720 с чёрными полями по бокам. Deko3d выполняет растеризацию, пиксельные шейдеры, проверку глубины и смешение цветов для основного и вспомогательных проходов. Временные текстуры остаются на GPU между проходами, а готовый кадр копируется в очередь вывода. Вершинные программы и деформация моделей выполняются на CPU. При несовместимом состоянии рантайм возвращается к CPU. Чтобы сразу запустить CPU-рендерер в 512×384, удерживай L при запуске NRO. Журнал показывает выбранный режим, размер кадра, время CPU и причину автоматического переключения. Частоту кадров на Switch пока предстоит измерить.

Для модели персонажа используются деформированные гостевым движком вершины и актуальные матрицы камеры и мира. Память гостя ограничена 192 МиБ. Гостевые и графические ресурсы используют отдельные области, текстуры освобождаются после последней ссылки.

Маршрут Single Race → Go Ski → Broken Back Mountain открывает выбор события Frozen Creek. После подтверждения рантайм загружает текстуры и исходный Lua-сценарий трассы из Data2.bnd. На кадре №572 в Linux видны рельеф склона, скалы и маркеры маршрута. `race-input.txt` в архиве содержит сценарий для проверки этой последовательности.

Оригинальные звуковые банки FSB3 читаются с SD-карты. Микшер декодирует PCM16 и IMA ADPCM, сохраняет стереоканалы музыки и учитывает положение игровых эффектов. По окончании трека рантайм вызывает обработчик оригинальной игры, который выбирает следующую композицию. Switch получает стерео PCM 48 кГц через audout. Чтение, декодирование и подготовка буферов выполняются в аудиопотоке. При завершении `boot.log` сообщает, опустошалась ли очередь звука и сколько времени заняло самое долгое смешивание.

Вершины передаются в deko3d один раз на команду рисования, порядок треугольников задаётся индексами. `boot.log` сообщает 95-й процентиль времени кадра, максимум за 30 кадров и число кадров дольше 33,3 мс. Тестовый маршрут Linux проходит от создания профиля до начала спуска на Frozen Creek с музыкой и эффектами. Проверка изображения, частоты кадров и вывода audout на реальной Switch ещё предстоит.

## Воспроизведение

Из каталога `freakout-demo-runtime`:

```sh
python -m pip install -r requirements.txt
python native/generate.py /path/to/demo/FreakOut.exe /path/to/pcrecomp /path/to/demo --checkpoint race
python native/generate_gpu.py /path/to/demo native/generated/gpu_shaders.inc
make -C native
```

Генератор использует исходные файлы демки, пишет в `native/generated/` гостевые блоки, таблицу импорта и шейдерный байткод. Сборка Switch использует devkitA64, libnx, deko3d и компилятор шейдеров uam. Ревизия PCRecomp указана в `freakout-demo-runtime/README.md`.

На Linux с заголовками OpenSSL и libcrypto:

```sh
cc -O1 -I native/generated -c native/generated/blocks.c -o /tmp/freakout-blocks.o
cc -O2 -I native/generated -I switch native/source/*.c switch/freakout_messages.c \
  /tmp/freakout-blocks.o -lcrypto -lm -o /tmp/freakout-native
/tmp/freakout-native /path/to/demo /tmp/freakout-menu.ppm 420 /path/to/menu-input.txt > /tmp/freakout-native.log
```

Для воспроизведения нажатия B во время Loading:

```sh
printf '20 01 1\n24 01 0\n' > /tmp/freakout-boot-input.txt
/tmp/freakout-native /path/to/demo /tmp/freakout-language.ppm 142 /tmp/freakout-boot-input.txt
```

Переменная `FREAKOUT_HALF_RESOLUTION=1` включает на Linux режим отрисовки Switch для сравнения кадров и производительности.

Для повторения теста используй чистую папку демки без сохранённого профиля. Сценарий ввода читает номер кадра, шестнадцатеричный DirectInput scan code и значение 0 или 1 в каждой строке. `menu-input.txt` в архиве содержит сценарий подтверждения языка, титульного экрана и создания профиля.

Проверка относительной адресации, масок каналов и параллельной инструкции пиксельного шейдера:

```sh
cc -O2 -Wall -Wextra -Werror tests/shader_test.c native/source/shader.c -lm -o /tmp/freakout-shader-test
/tmp/freakout-shader-test
```

Для записи микса в тесте Linux задай `FREAKOUT_AUDIO_WAV=/tmp/freakout.wav`. Проверка PCM, стерео IMA ADPCM, конца сэмпла и зацикливания запускается отдельно.

```sh
cc -O2 -Wall -Wextra -Werror tests/audio_mixer_test.c native/source/audio_mixer.c -o /tmp/freakout-audio-test
/tmp/freakout-audio-test
```

`--checkpoint draw --out /tmp/freakout-loading` создаёт эталон для отдельной проверки кадра Loading. Передай файл `/tmp/freakout-loading/reference.json` вместе с журналом прогона на семь кадров и его PPM в `native/verify_frame.py`. Проверка сверяет хеши чтений архива, загруженных текстур и геометрии шести команд отрисовки.

`--checkpoint race` собирает расширенное покрытие x86-трассы вплоть до спуска на Frozen Creek. Оно предназначено для разработки нативного рантайма.
