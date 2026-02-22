/*
 * test_second.c — WASM-сторона демонстрации callback через FreeRTOS Timer.
 *
 * ПРОБЛЕМА callback в WASM:
 *   FreeRTOS таймер вызывает callback из нативного потока таймера.
 *   WASM-функция не может быть передана как указатель напрямую в нативный код —
 *   нативный код не знает WASM-адресное пространство. Нужен "мост":
 *
 *   WASM                          Нативная сторона (ESP32)
 *   ────────────────────          ──────────────────────────────────────
 *   xTimerCreate(                 native_xTimerCreate():
 *     name,                         - сохраняет wasm_func_idx + module_inst
 *     period_ms,                    - создаёт реальный FreeRTOS таймер
 *     auto_reload,                  - в pvTimerID кладёт структуру-мост
 *     timer_id (uint32),            - нативный callback вызывает WASM
 *     wasm_cb_func_idx (uint32)       через wasm_runtime_call_wasm()
 *   ) -> uint32 timer_handle
 *
 *   Сложность: WASM не может передать указатель на функцию напрямую.
 *   Вместо этого передаётся ИНДЕКС функции в таблице WASM-модуля (funcref),
 *   а нативная сторона использует wasm_runtime_call_indirect() для вызова.
 */

#include <stdio.h>
#include <stdint.h>

/* ── Типы (непрозрачные хэндлы — просто uint32 в WASM-пространстве) ── */
typedef uint32_t TimerHandle_t;
typedef uint32_t TickType_t;

/* ── Импортируемые нативные функции ── */

/*
 * xTimerCreate_native:
 *   name        - строка (указатель в линейной памяти WASM)
 *   period_ms   - период в миллисекундах (нативная сторона сама делает pdMS_TO_TICKS)
 *   auto_reload - 1 = pdTRUE, 0 = pdFALSE
 *   timer_id    - произвольное uint32 значение (pvTimerID, user data)
 *   cb_func_idx - ИНДЕКС функции в таблице WASM-модуля (НЕ указатель!)
 *
 * Возвращает: непрозрачный uint32 хэндл таймера (0 = ошибка)
 *
 * МУТОРНОСТЬ №1: нельзя передать &test_timer_cb напрямую —
 *   нативный код не может вызвать WASM-функцию по её адресу.
 *   Передаём table index через __indirect_function_table.
 */
extern TimerHandle_t xTimerCreate_native(const char *name,
                                          uint32_t    period_ms,
                                          uint32_t    auto_reload,
                                          uint32_t    timer_id,
                                          uint32_t    cb_func_idx);

/*
 * xTimerStart_native / xTimerStop_native / xTimerDelete_native:
 *   handle      - хэндл, полученный от xTimerCreate_native
 *   ticks_wait  - timeout ожидания в тиках (0 = не ждать)
 * Возвращает: 1 = pdPASS, 0 = pdFAIL
 */
extern uint32_t xTimerStart_native(TimerHandle_t handle, uint32_t ticks_wait);
extern uint32_t xTimerStop_native(TimerHandle_t handle,  uint32_t ticks_wait);
extern uint32_t xTimerDelete_native(TimerHandle_t handle, uint32_t ticks_wait);

/*
 * vTaskDelay_native:
 *   ms - задержка в миллисекундах
 *
 * МУТОРНОСТЬ №2: стандартный vTaskDelay(pdMS_TO_TICKS(x)) недоступен
 *   из WASM напрямую. portTICK_PERIOD_MS — нативная константа,
 *   неизвестная в WASM. Нативная обёртка принимает ms и сама конвертирует.
 */
extern void vTaskDelay_native(uint32_t ms);

/* ── WASM-callback для таймера ──
 *
 * МУТОРНОСТЬ №3: сигнатура callback в WASM отличается от нативной.
 *   Нативный FreeRTOS callback: void cb(TimerHandle_t xTimer)
 *   WASM callback получает: uint32_t wasm_timer_handle, uint32_t timer_id
 *   Нативная сторона сама распаковывает контекст и передаёт эти аргументы.
 *
 * МУТОРНОСТЬ №4: нативная сторона должна иметь экземпляр модуля (module_inst)
 *   и exec_env для вызова wasm_runtime_call_wasm() — это всё нужно хранить
 *   в структуре-мосте (wasm_timer_ctx_t), которую нативный callback достаёт
 *   из pvTimerGetTimerID().
 */
static void test_timer_cb(uint32_t wasm_timer_handle, uint32_t timer_id)
{
    static int tick = 0;
    printf("test_timer_cb: tick=%d, wasm_timer_handle=0x%08X, timer_ud=0x%08X\n",
           tick++, wasm_timer_handle, timer_id);
}

/* ── Получение table index функции ──
 *
 * МУТОРНОСТЬ №5: чтобы передать функцию как table index,
 *   в clang/wasm нужно явно взять её через __builtin_wasm_table_get
 *   или объявить table и использовать косвенный вызов.
 *   Самый простой способ — объявить массив указателей на функции,
 *   компилятор поместит их в __indirect_function_table и мы можем
 *   получить индекс через арифметику указателей.
 *
 * Используем трюк: объявляем typedef и получаем table slot через
 *   указатель на функцию — в wasm32 указатель на функцию IS table index.
 */
typedef void (*timer_cb_t)(uint32_t, uint32_t);

int main(int argc, char **argv)
{
    TimerHandle_t t = 0;

    /* Получаем table index функции test_timer_cb.
     * В wasm32 функциональный указатель == индекс в indirect function table.
     * МУТОРНОСТЬ: это не настоящий адрес памяти! Нативная сторона не может
     * разыменовать его как void* — только передать в wasm_runtime_call_indirect(). */
    timer_cb_t cb_ptr = test_timer_cb;
    uint32_t cb_func_idx = (uint32_t)(uintptr_t)cb_ptr;

    printf("=== WASM Timer Callback Demo ===\n");
    printf("test_timer_cb table index = %u\n", cb_func_idx);
    printf("(В нативном коде это не адрес! Это индекс в WASM indirect table.)\n\n");

    /* МУТОРНОСТЬ №6: создание таймера требует передачи 5 аргументов вместо
     * стандартных FreeRTOS 5 — но типы другие (нет указателя на функцию,
     * есть uint32 индекс; нет TickType_t, есть uint32 ms). */
    t = xTimerCreate_native(
        "tcb",          /* имя таймера */
        2000,           /* период: 2000 мс (нативная сторона конвертирует в тики) */
        1,              /* auto_reload: pdTRUE */
        0xDEADFACE,     /* timer_id: произвольный user data (uint32) */
        cb_func_idx     /* ИНДЕКС callback в WASM table, НЕ указатель! */
    );

    if (t) {
        printf("Timer created, handle=0x%08X\n", t);
        xTimerStart_native(t, 0);
        printf("Timer started\n\n");
    } else {
        printf("ERROR: xTimerCreate_native failed\n");
    }

    for (int i = 0; i < 2; i++) {
        printf("Main loop iteration = %d\n", i);
        vTaskDelay_native(10000); /* 10 секунд */
    }

    printf("\nAll tests completed.\n");
    vTaskDelay_native(2000);

    if (t) {
        printf("Stopping and deleting timer...\n");
        xTimerStop_native(t, 0);
        xTimerDelete_native(t, 0);
        printf("Timer stopped and deleted.\n");
    }

    printf("\ndl1\n");
    vTaskDelay_native(20000); /* 20 секунд */
    printf("\nmain exit\n");

    return 0;
}
