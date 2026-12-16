# KillAura: visible camera rotation

Запрос: переписать ротацию KillAura Bedrock, исключить silent и пакетное наведение.

Изменения:
- CameraRotation.hpp: управление скоростью/ускорением, торможение перед целью, кратчайший путь yaw. Углы в градусах, скорость в градусах/с, ускорение в градусах/с²; dt в секундах, ограничен 0.05 с. Математика направления сохранена из проекта: Y вверх, yaw=0 смотрит вдоль +Z, положительный yaw поворачивает к -X, положительный pitch вниз.
- updateKillaura: реальная запись углов через существующий setViewAngles на каждом обновлении. Из четырёх точек на высотах 35/50/65/82% фактического AABB выбирается видимая точка с наименьшей угловой ошибкой. Эти доли — параметры алгоритма, не игровые оффсеты и не анатомические кости.
- Убраны временная подмена углов normalTick и восстановление камеры.
- handleKillauraPacket больше не записывает rotation, head rotation, interact rotation, camera orientation и векторы движения. Он читает обычные углы для проверки атаки. Существующий обработчик пакетов оставлен для очереди атак и sprint/crit; это не полностью беспакетный модуль.
- Атака разрешена только по лучу внутри настоящего AABB, без расширения. Перед исполнением повторно проверяются текущая камера, дистанция и препятствия; точка удара пересчитывается.
- В меню единственный режим Smart (camera); старые сохранённые значения режима приводятся к нему. Скорость берётся из существующего ползунка, pitch использует 70% этой скорости.

Исходник: /storage/emulated/0/Download/Killaura1-source.zip.
Исходный архив не изменён. Offsets.hpp и зависимости не менялись. Их соответствие реальному игровому билду здесь не подтверждено. В исходных комментариях встречается 1.26.60.04_RC3, но это не результат нашей проверки. Версия игры пользователя неизвестна.

Проверка сборки:
Из корня проекта выполнено:

```sh
clang++ -std=c++20 -fno-exceptions -fPIC -Iapp/src/main/cpp/common -Iapp/src/main/cpp/combatstate -Iapp/src/main/cpp/third_party -c app/src/main/cpp/aimassist/AimAssist.cpp -o /data/data/com.termux/files/usr/tmp/Killaura-AimAssist.o
clang++ -std=c++20 -fno-exceptions -fPIC -Iapp/src/main/cpp/common -Iapp/src/main/cpp/combatstate -Iapp/src/main/cpp/third_party -Iapp/src/main/cpp/preloader/include -c app/src/main/cpp/aimassist/ClientBridge.cpp -o /data/data/com.termux/files/usr/tmp/Killaura-ClientBridge.o
```

Обе команды завершились с кодом 0 после исправления оставшегося обращения к удалённому m_kaTickSavedRotation. После добавления выбора видимых точек AimAssist.cpp пересобран с кодом 0.

Остальные единицы компиляции проверены Python subprocess.run, код 0 для каждой. Точный шаблон команды:

```sh
clang++ -std=c++20 -fno-exceptions -fPIC -DENTT_SPARSE_PAGE=2048 -DENTT_PACKED_PAGE=128 -Iapp/src/main/cpp/common -Iapp/src/main/cpp/combatstate -Iapp/src/main/cpp/third_party -Iapp/src/main/cpp/preloader/include -c app/src/main/cpp/FILE -o /data/data/com.termux/files/usr/tmp/Killaura-STEM.o
```

FILE: aimassist/aimassist.cpp, aimassist/AntiBot.cpp, aimassist/Esp.cpp, aimassist/Fullbright.cpp, aimassist/InventorySwap.cpp, common/GameEcs.cpp. STEM — имя файла без расширения. Это компиляция объектов, не линковка libaimassist.so.

```sh
sh gradlew :app:assembleDebug -PdisableCrashlyticsUpload --offline
```

Код 1: JAVA_HOME is not set and no 'java' command could be found in your PATH. APK не собран; Java-изменения компилятором не проверены. CMake тоже не найден в PATH. В исходном app/build.gradle указан compileSdkVersion 36, ABI arm64-v8a. Для полной сборки нужен настроенный Android toolchain с JDK, SDK, NDK и CMake по конфигурации проекта.

Изолированные проверки:

```sh
clang++ -std=c++20 -Wall -Wextra -Werror -Iapp/src/main/cpp/aimassist /data/data/com.termux/files/usr/tmp/check_killaura_rotation.cpp -o /data/data/com.termux/files/usr/tmp/check_killaura_rotation
/data/data/com.termux/files/usr/tmp/check_killaura_rotation
```

Обе команды: код 0. Проверены сходимость на 30/60/144 Гц для 75 сочетаний начального и конечного yaw, кратчайший путь через ±180°, ограничения скорости и ускорения, отсутствие ухода от цели, предел pitch и нулевой/NaN dt. Scratch-файл оставлен во временном каталоге, не добавлен в проект.

Проверка в игре: не выполнена. Не наблюдались процесс игры, изображение камеры, сетевой обмен и попадания. Первое необходимое действие: собрать APK в настроенном Android окружении и проверить в локальном мире, что камера действительно следует RotationComponent на конкретном билде. Затем проверить поворот через ±180°, движение цели, препятствие, смену цели и выключение модуля. Установленная версия Minecraft и журнал запуска нужны, если существующий резолвер не инициализируется.
