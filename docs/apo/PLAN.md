# VoiceDeck sAPO (Direct Mic Injection) — план реализации

Статус: редакция 2, исправленная по итогам WDK-ревью.
Область: второй режим вывода звука (прямая инъекция в физический микрофон через
пользовательский APO). Кабельный режим остаётся рабочим и не переписывается.

## 1. Факты, проверенные по WDK

`audioenginebaseapo.h` (Windows Kits 10.0.28000.0) определяет для
`GUID {d04e05a6-594b-4fb6-a80d-01af5eed7d1d}`:

| PID | Свойство | Назначение |
|----:|----------|------------|
| 1 | `PKEY_FX_PreMixEffectClsid` | устаревший (Vista/Win7) |
| 2 | `PKEY_FX_PostMixEffectClsid` | устаревший (Vista/Win7) |
| 5 | `PKEY_FX_StreamEffectClsid` | SFX |
| 6 | `PKEY_FX_ModeEffectClsid` | MFX |
| 7 | `PKEY_FX_EndpointEffectClsid` | EFX |
| 13 | `PKEY_CompositeFX_StreamEffectClsid` | composite SFX |
| 14 | `PKEY_CompositeFX_ModeEffectClsid` | composite MFX |
| 15 | `PKEY_CompositeFX_EndpointEffectClsid` | composite EFX |

- EFX не поднимается для устройств записи (Capture); на микрофоне Windows Audio
  Engine использует только SFX и MFX.
- Целевой слот: **MFX (`,6` / composite `,14`)**. Он применяется и к DEFAULT, и к
  COMMUNICATIONS и создаёт один инстанс на режим, а не инстанс на каждый
  клиентский поток, как SFX.
- Фактическое имя библиотеки в установленном WDK:
  `audiobaseprocessingobject.lib` (+ `audiomediatypecrt.lib`); заголовки
  `baseaudioprocessingobject.h` и `audioenginebaseapo.h` лежат в
  `Windows Kits\10\Include\<ver>\um`, а не только в отдельном WDK-дереве.

## 2. Форматы и каналы

- APO принимает **только `WAVE_FORMAT_IEEE_FLOAT` (32-bit)**. На любой другой
  формат `IsInputFormatSupported` / `IsOutputFormatSupported` возвращают
  `S_FALSE` с предложенным IEEE_FLOAT-форматом тех же частоты/каналов. Windows
  Audio Engine сам вставляет системный FormatConverter между драйвером/клиентом
  и APO. Внутри DLL нет битовой арифметики PCM16/PCM24, только float32 SIMD.
- `audiodg.exe` внутри работает в 32-bit float, поэтому это единственный формат,
  который реально нужен APO.
- Все три кольца Shared Memory (`rawMic`, `processedVoice`, `soundboard`)
  используют **ровно `apoTx.channels`** (1 или 2) и частоту устройства.
  Приведение моно-микрофона к стерео для DSP/RVC и обратное сведение делает
  worker в `Voicedeck.exe`, вне RT-ограничений. `voiceTx` не задаёт отдельный
  stereo-формат колец.

## 3. Shared Control Block

Исправления относительно редакции 1:

- `voiceWetTarget` принадлежит **worker** (его пишет Voicedeck.exe), перенесён
  из APO-owned секции.
- `writePos` и `readPos` каждого кольца разнесены по разным кэш-линиям.
- `logRing` имеет одного писателя (`APOProcess`); `LockForProcess` пишет только
  счётчики ошибок в ControlBlock.
- Добавлен `workerWaiting` для подавления `SetEvent` в простое.

```cpp
namespace vd::ipc {

struct alignas(64) RingControl {
    alignas(64) std::atomic<uint64_t> writePos; // producer-owned
    alignas(64) std::atomic<uint64_t> readPos;  // consumer-owned
    uint32_t capacitySamples;                   // power of two, in float
    uint32_t dataOffset;                       // bytes from mapping base
};

struct alignas(64) ControlBlock {
    // identity (written by the APO before magic is published)
    uint32_t magic;                 // 'VDPC'
    uint16_t version;
    uint16_t controlSize;
    uint32_t epoch;                 // ++ on every LockForProcess / format change
    uint32_t endpointHash;
    FormatDesc apoTx;               // F32, device rate, device channels
    FormatDesc ringTx;              // same channels/rate as apoTx

    // APO-owned
    alignas(64) std::atomic<uint32_t> apoState;
    std::atomic<uint32_t> apoHeartbeat;     // ++ every APOProcess
    std::atomic<uint64_t> apoFrames;
    std::atomic<uint32_t> bypassGen;
    std::atomic<uint32_t> apoStatus;
    RingControl rawMic;                    // APO -> worker
    RingControl logRing;                   // APOProcess only, single writer

    // worker-owned
    alignas(64) std::atomic<uint32_t> workerState;
    std::atomic<uint32_t> workerHeartbeat;  // ++ every rendered quantum
    std::atomic<uint32_t> workerWaiting;    // 1 while blocked in WaitForSingleObject
    std::atomic<uint64_t> workerFrames;
    std::atomic<uint32_t> pipelineDelayFrames;
    std::atomic<uint32_t> voiceWetTarget;   // 0/1, written by Voicedeck.exe
    std::atomic<uint32_t> workerStatus;
    RingControl processedVoice;            // worker -> APO
    RingControl soundboard;                // worker -> APO

    // telemetry: exactly one writer per counter
    alignas(64) std::atomic<uint64_t> underrunRaw, underrunVoice, underrunSfx,
                                       overrunRaw, droppedVoice;
};

} // namespace vd::ipc
```

## 4. Пробуждение worker и watchdog

- `workerWaiting` убирает лишние системные вызовы: пока worker рендерит или
  VoiceDeck закрыт, `APOProcess` не вызывает `SetEvent`.
- Протокол без lost wakeup:
  - worker: `waiting.store(1, seq_cst); fence(seq_cst);`
    перепроверить `rawMic`; если данные есть — `waiting.store(0)` и рендерить;
    иначе `WaitForSingleObject(event, timeout)`;
  - APO: записать данные в кольцо; `fence(seq_cst);`
    если `waiting.load(seq_cst) != 0` — `SetEvent`.
  Полный fence нужен из-за классического store-load переупорядочивания
  (Dekker), а не только acquire/release.
- `SetEvent` остаётся единственным системным вызовом в `APOProcess`, и только
  когда worker действительно спит. Строгий режим без syscall: worker ждёт на
  event с таймаутом 2 мс и обрабатывает кольцо по таймеру.
- Watchdog: worker инкрементирует `workerHeartbeat` каждый квант. APO считает
  **обработанные кадры** с момента последнего изменения (не миллисекунды через
  QPC): порог 150–200 мс = 7200–9600 кадров @48k. При превышении — fade-out
  5 мс и прозрачный `memcpy` входа в выход. При возврате heartbeat — priming и
  fade-in.

## 5. Регистрация в реестре

- Эндпоинт: `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Capture\{GUID}\FxProperties`
  - `{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},6` = CLSID APO (MFX);
  - при наличии composite-цепочки драйвера не перезаписывать её, а добавлять
    `,14` через `PKEY_CompositeFX_ModeEffectClsid`.
- `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Audio`:
  `DisableProtectedAudioDG = 1` (DWORD) на время активного APO.
- Перед изменением: `reg export` затронутых веток в `data\apo\backup-<ts>.reg`
  + JSON-манифест (endpoint GUID, Device Instance Path, friendly name,
  изменённые значения). Восстановление при удалении и при обновлении
  драйвера/Windows (сопоставление по Device Instance Path, не по GUID).
- После изменения FxProperties требуется перезапуск `Audiosrv` (через
  `Restart-Service -Force`) с явным предупреждением пользователю.
- Регистрировать APO только на одном выбранном микрофоне; owner-mutex
  `Global\Voicedeck_APO_Owner_v1` защищает от нескольких инстансов.

## 6. Подпись и Protected Audio

- Обычная Authenticode/EV-подпись **не** загружает DLL в `audiodg.exe`, когда
  тот работает как Protected Process Light. Для PPL нужна подпись Microsoft
  WHQL с page hashes.
- Поэтому `DisableProtectedAudioDG = 1` нужен не только для dev-сборок, а для
  работы режима в принципе (до получения WHQL-подписи).
- В UI обязательно предупредить: пока sAPO-режим включён, в системе не работает
  защищённый DRM-звук (например, 4K Netflix в Edge), пока режим не отключён.
- При удалении/выключении режима значение `DisableProtectedAudioDG`
  восстанавливается.

## 7. Сборка

- APO-таргет опционален: `-DVOICEDECK_ENABLE_APO=ON`, чтобы обычная сборка
  VoiceDeck не требовала WDK.
- Первый шаг: минимальный `voicedeck_apo.dll` (~100 строк passthrough) и проверка
  `regsvr32` + загрузки в `audiodg.exe`, только потом трогать `AudioEngine.hpp`.
- Static CRT (`/MT`) для DLL, чтобы не тащить VC runtime в `audiodg`; при
  конфликте флагов с WDK-библиотекой зафиксировать рабочую комбинацию в CMake.

## 8. Фазы

1. **APO + регистратор**: passthrough DLL, COM-регистрация, backup/restore,
   UAC, перезапуск сервиса, статус в CLI/UI.
2. **IPC + саундборд**: ControlBlock, три SPSC-кольца, event, watchdog,
   underrun-фейды, worker-рендер, инъекция саундборда.
3. **Двусторонняя петля Voice Changer**: raw mic -> DSP/RVC -> processed,
   priming/delay controller, self-monitor, телеметрия.
4. **Абстракция бэкендов + UI**: `IAudioTransport` / `CableTransport` /
   `ApoTransport`, переключение режимов в настройках, repair, локализация.

## 9. Тест-чеклист (кратко)

- [ ] Форматы: 44.1/48/96/192 кГц, моно/стерео, F32; смена формата на лету.
- [ ] USB hotplug, Bluetooth HFP, отключение микрофона, эксклюзивный/RAW mode.
- [ ] Убийство VoiceDeck -> bypass <= 200 мс; перезапуск audiodg/Audiosrv.
- [ ] Discord (DEFAULT + COMMUNICATION), OBS, Teams, игры, Audacity.
- [ ] Клик-тесты старта/остановки/underrun; null-тест bypass; дрейф за час.
- [ ] Повреждённая shared memory -> APO не падает, уходит в bypass.
- [ ] Backup/restore реестра, обновление драйвера, repair.
- [ ] DRM-звук (Netflix 4K) предупреждён и проверен при выключенном режиме.
- [ ] Регресс кабельного режима.

## 10. Реализация (rev. 3)

### Уже в коде

| Компонент | Файлы | Состояние |
|---|---|---|
| APO COM + passthrough + RT-кольца + watchdog + фейды | `src/apo/` | собрано, проверено `apo_smoke` |
| ControlBlock / SPSC view / SharedSession / ApoClient | `src/ipc/` | собрано, проверено `ipc_smoke` |
| Регистратор MFX + backup/restore + `DisableProtectedAudioDG` | `src/core/platform/ApoInstaller.*` | `status` проверен, `install` требует admin |
| CLI `--apo status/install/repair/uninstall` | `src/app/main.cpp` | собрано |
| Ручная инъекция тона | `tools/apo-tone/` | собрано |
| APO worker в движке (`startApo`/`stopApo`, тот же `renderBlock`) | `src/core/engine/AudioEngine.*` | собрано |
| Переключение режима: `Settings`, CLI `mode`, UI-селектор | `settings`, `App`, `web/` | собрано |
| UAC-поток установки/удаления из UI (`runElevatedAndWait`) | `Elevation`, `UiApp`, `web/` | собрано, требует UAC-теста |
| Гейт режима по факту регистрации + fallback на кабель | `App::setOutputMode`/`init` | проверено на NOT INSTALLED |
| Реальный статус подключения `apoAttached` | `AudioEngine` | собрано |
| Метаданные `AudioEngine\AudioProcessingObjects` + SFX-слот | `ApoFactory`, `ApoInstaller` | собрано |
| Установка на все микрофоны + авто-починка при запуске от админа | `ApoInstaller`, `App` | собрано |
| Диагностический лог `C:\ProgramData\VoiceDeck\apo.log` | `ApoDiagnostics.hpp` | собрано |

APO реализует весь RT-контракт: `APOProcess` не аллоцирует, не лочит, не читает
реестр и не бросает исключений; `SetEvent` вызывается только при
`workerWaiting != 0`; watchdog считается в обработанных кадрах, а не по QPC;
`RingControl` разносит `writePos`/`readPos` по разным кэш-линиям.

### Уточнения, найденные при реализации

- DACL: `GRGW` на event **не** даёт `SYNCHRONIZE` (generic mapping event-объекта
  не включает wait-право в GENERIC_READ/WRITE). Используется явная маска
  `0x100007` = `SYNCHRONIZE | EVENT_QUERY/MODIFY_STATE | FILE_MAP_READ/WRITE`.
- `CBaseAudioProcessingObject` наследует три `IUnknown` (по одному на APO-
  интерфейс): конкретный APO обязан сам реализовать
  `QueryInterface/AddRef/Release`.
- В установленном WDK библиотека называется `audiobaseprocessingobject.lib`
  (+ `audiomediatypecrt.lib`), заголовки лежат в `Windows Kits\...\um`.
- `CBaseAudioProcessingObject` принимает `APO_REG_PROPERTIES*` (см.
  `CRegAPOProperties<N>`).
- Аудиодвижок признаёт DLL sAPO только при реализации
  `IAudioSystemEffects` (у нас `IAudioSystemEffects2` + `GetEffectsList`).
- Кроме `HKCR\CLSID\{...}` обязателен ключ метаданных
  `HKCR\AudioEngine\AudioProcessingObjects\{CLSID}` (`Flags`,
  `NumAPOInterfaces`, `APOInterface0`, лимиты соединений). Без него движок
  игнорирует APO, даже если `FxProperties` заполнен правильно.
- Для устройств записи движок поднимает **SFX** (`,5`), а не MFX: именно так
  регистрирует микрофоны Equalizer APO. `PKEY_*_ProcessingModes_Supported_For_Streaming`
  (`,5`) обязателен, иначе APO считается discovery-only.
- На Win11 `Initialize` приходит с `APOInitSystemEffects3`; базовая реализация
  WDK знает только v1/v2 и отвергает такой размер, из-за чего APO молча
  выпадает из графа. Наша реализация валидирует общий заголовок и принимает
  любую версию.
- Несколько инстансов (SFX на каждый поток) делят одну секцию; инъекцию ведёт
  ровно один — выборы через `apoOwnerId`/`apoOwnerTick`.
- `PKEY_AudioEndpoint_Disable_SysFx` (`{1da5d803-...},5`) отключает все sAPO;
  Windows сама ставит 1 после 10 сбоев APO. Установщик бэкапит и сбрасывает его
  в 0, удаление восстанавливает.
- APO не должен иметь встроенного манифеста (WDK-требование для protected
  audio) — `/MANIFEST:NO`.

### Остаток работ

- Repair после обновлений драйвера по Device Instance Path и расширенные
  UI-статусы регистрации.
- Подпись APO (WHQL для PPL).
- Реальный прогон в `audiodg.exe` + Discord/OBS, тюнинг priming и задержек,
  проверка числа инстансов APO на целевом эндпоинте.

