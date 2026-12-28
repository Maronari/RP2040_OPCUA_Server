# Карта задач FreeRTOS и параллелизма

Каждая точка вызова `xTaskCreate*` первого уровня (собственного кода) в
репозитории (подтверждено сквозным grep по репозиторию, исключая
`libraries/`, `port/` и `build*/`) находится в
[app/basic_profile/main.c](../../app/basic_profile/main.c). Есть ровно одно
совпадение вне этого модуля — в `examples/opc_dhcp/w5x00_opc_dhcp.c`,
защищённое флагом `BUILD_LEGACY_EXAMPLES=OFF` (по умолчанию) и не входящее в
поставляемую прошивку. **Нигде в собственном коде не используется
`xTaskCreateStatic`.**

## Таблица задач

| Задача | Место создания | Функция входа | Приоритет | Стек | Условие |
| --- | --- | --- | --- | --- | --- |
| `InitTask` | `main` | `app_init_task` | 4 | 6 КиБ | при запуске |
| `OtaBootWindow` | `main` | `app_ota_boot_window_task` | 5 | 7 КиБ | только неподтверждённый кандидат |
| `NetworkTask` | `app_init_task` | `network_manager_task` | 2 | 4 КиБ | всегда |
| `SensorTask` | `app_init_task` | `sensor_manager_task` | 3 | 2 КиБ | в том числе без каналов |
| `TimeTask` | `app_init_task` | `time_service_task` | 3 | 2 КиБ | всегда |
| `AlarmTask` | `app_init_task` | `alarm_service_task` | 3 | 2 КиБ | всегда |
| `AuditTask` | `app_init_task` | `audit_journal_service_task` | 1 | 2 КиБ | всегда |
| `OpcUaTask` | `app_init_task` | `opcua_model_task` → `model_core_task` | 1 | 64 КиБ | кроме `W5X00_DIAGNOSTIC_NO_OPCUA` |
| `WatchdogTask` | `app_start_watchdog_task` | `watchdog_task` | 3 | 1 КиБ | после запуска контроля задач |

`InitTask` и `OtaBootWindow` завершаются после запуска. При обычной загрузке
контроль запускает `InitTask`, при обновлении — `OtaBootWindow` только после
подтверждения кандидата. Сроки и точки контроля описаны в
[отчёте T2.2](../releases/v0.6.2-t2.2-verification.md).

```mermaid
graph TD
    InitTask["InitTask (приоритет 4, 6 КиБ)<br/>выполняется один раз, самоудаляется"]
    NetworkTask["NetworkTask (приоритет 2, 4 КиБ)<br/>network_manager_task"]
    SensorTask["SensorTask (приоритет 3, 2 КиБ)<br/>sensor_manager_task"]
    TimeTask["TimeTask (приоритет 3, 2 КиБ)<br/>time_service_task"]
    AlarmTask["AlarmTask (приоритет 3, 2 КиБ)<br/>alarm_service_task"]
    OpcUaTask["OpcUaTask (приоритет 1, 64 КиБ)<br/>model_core_task"]
    WatchdogTask["WatchdogTask (приоритет 3, 1 КиБ)<br/>watchdog_task"]

    InitTask -->|создаёт| NetworkTask
    InitTask -->|создаёт| SensorTask
    InitTask -->|создаёт| TimeTask
    InitTask -->|создаёт| AlarmTask
    InitTask -->|создаёт| OpcUaTask
    InitTask -->|создаёт| AuditTask
    InitTask -->|обычная загрузка| WatchdogTask
    OtaBootWindow -->|после подтверждения| WatchdogTask
```

## Тела циклов задач

| Задача | Механизм цикла | Тело |
| --- | --- | --- |
| `NetworkTask` | `vTaskDelayUntil`, 10 мс | `w5x00_ethernet_driver_poll(&g_driver)` **вызывается напрямую из задачи сервиса** (`network_manager.c:234`), затем `network_manager_update_status()` (`:235`) |
| `SensorTask` | `vTaskDelayUntil`, период из `sensor_manager_resolve_poll_period_ms()` | повторно активирует конфигурацию при изменении ревизии (`sensor_manager.c:401-404`), `channel_manager_poll_all()` (`:407`), `sensor_manager_record_channel_history()` (`:408`) |
| `TimeTask` | `vTaskDelayUntil`, 1000 мс | читает/пишет состояние, запускает SNTP после `network_manager_is_ready()` (`time_service.c:103-108`), читает RTC (`:110-111`), выводит флаг качества (`:114-125`) |
| `AlarmTask` | `vTaskDelayUntil`, 500 мс | `alarm_service_evaluate_all()` (`alarm_service.c:417`) → перебирает снимки каналов, `alarm_service_evaluate_channel()` для каждого канала |
| `OpcUaTask` | `while(1)`, `UA_Server_run_iterate` + ограниченная задержка `vTaskDelay` 10-100 мс | см. [opcua-flow.md](opcua-flow.md) |
| `AuditTask` | уведомление или 1000 мс | проход обработчика журнала и отчёт о работе хранилища |
| `WatchdogTask` | `vTaskDelay`, до 250 мс на base и 50 мс на industrial | единое разрешение `supervision_evaluate()` для RP2350 и подключённого TPS3851, вне окна OTA и без аварийного запрета |

В [промышленном профиле](../releases/v0.6.2-t4-verification.md)
`SensorTask` опрашивает плату не чаще раза в секунду, без ожидания мьютекса
активации. Через три секунды без обновления DeviceHealth показывает
недоступность данных. Ошибки измерений отмечают деградацию сбора данных.
Если задача продолжает работать, они не останавливают обслуживание watchdog.

**Наблюдение**: `network_manager_task` (в `services/`) вызывает функцию
опроса драйвера W5500 напрямую (`w5x00_ethernet_driver.c`, функция
`w5x00_ethernet_driver_poll`), минуя промежуточную абстракцию. Это вызов
сервисом публичного API драйвера — предусмотренное направление
`drivers -> services`, а не нарушение правила
[AGENTS.md](../../AGENTS.md) "сервисы не должны напрямую работать с
оборудованием" (сам доступ к периферии остаётся внутри `drivers/`,
[hardware.md](hardware.md)) — отмечено здесь только потому, что
поверхностный grep по вызовам с именами драйверов внутри `services/` иначе
выглядел бы подозрительно.

## Наблюдение по схеме приоритетов

`OpcUaTask` — с большим отрывом самый большой стек (64 КиБ) и задача,
владеющая стеком протокола open62541 — выполняется с **самым низким**
прикладным приоритетом (1). `NetworkTask` (цикл опроса Ethernet) —
следующий по приоритету снизу (2). `SensorTask`/`TimeTask`/`AlarmTask`/
`WatchdogTask` делят приоритет 3. Приоритет `InitTask` равен 4, у `OtaBootWindow` он равен 5. `InitTask`
выполняется лишь непродолжительное время при загрузке. Приведено как
архитектурное наблюдение, корректность в рамках этой документации не
оценивается.

## Примитивы синхронизации (перекрёстные ссылки на другие слои)

Этот документ описывает топологию задач; мьютексы/критические секции,
которые затрагивает каждая задача, задокументированы рядом с состоянием,
которое они защищают:

- Мьютекс FreeRTOS `flash_operation_coordinator`, сериализующий все вызовы
  стирания/программирования Flash — [hardware.md](hardware.md#flash-driver-layer).
- Критические секции кольцевого буфера истории по каналам (ограниченные по
  фрагменту, никогда не блокирующие весь скан целиком) —
  [persistence.md](persistence.md) и
  [docs/known_limits.md](../known_limits.md).
- Блокировки реестра каналов / промежуточного хранения конфигурации —
  [modules/services.md](modules/services.md).

## Связанная документация

- [startup-flow.md](startup-flow.md) — как эти задачи создаются.
- [state-ownership.md](state-ownership.md) — глобальное/статическое
  состояние, которое читает или пишет каждая задача.
- [opcua-flow.md](opcua-flow.md) — внутренний жизненный цикл сервера
  `OpcUaTask`.
