/*
 * Copyright (C) 2019-21 Intel Corporation and others.  All rights reserved.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "wasm_export.h"
#include "bh_platform.h"
#include "test_wasm.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_cpu.h"
#include "esp_timer.h"

#define IWASM_MAIN_STACK_SIZE (32 * 1024)
#define LOG_TAG "wamr"

/* ── Embedded WASM binaries ───────────────────────────────────────────────*/
extern const uint8_t test_simple_wasm_start[] asm("_binary_test_simple_wasm_start");
extern const uint8_t test_simple_wasm_end[]   asm("_binary_test_simple_wasm_end");

extern const uint8_t test_second_wasm_start[] asm("_binary_test_second_wasm_start");
extern const uint8_t test_second_wasm_end[]   asm("_binary_test_second_wasm_end");

/* ═══════════════════════════════════════════════════════════════════════════
 * Нативные функции: CPU / время
 * ═══════════════════════════════════════════════════════════════════════════ */

static uint64_t native_get_cpu_cycles(wasm_exec_env_t exec_env) {
    (void)exec_env;
    return (uint64_t)esp_cpu_get_cycle_count();
}

static uint32_t native_get_cpu_freq_mhz(wasm_exec_env_t exec_env) {
    (void)exec_env;
    return (uint32_t)esp_rom_get_cpu_ticks_per_us();
}

static uint64_t native_get_time_us(wasm_exec_env_t exec_env) {
    (void)exec_env;
    return (uint64_t)esp_timer_get_time();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Нативные обёртки FreeRTOS Timer — мост для WASM callback
 *
 * ПРОБЛЕМА: FreeRTOS xTimerCreate принимает указатель на callback-функцию.
 * WASM не может передать нативный указатель — у него своё адресное
 * пространство. Вместо этого WASM передаёт ИНДЕКС функции в таблице
 * косвенных вызовов (indirect function table).
 *
 * Нативный callback native_timer_callback() вызывается FreeRTOS из потока
 * таймера. Он достаёт wasm_timer_ctx_t из pvTimerGetTimerID() и вызывает
 * WASM-функцию через wasm_runtime_call_indirect() по её table index.
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef struct {
    wasm_module_inst_t module_inst;  /* экземпляр WASM-модуля               */
    wasm_exec_env_t    exec_env;     /* exec_env основного потока (для ref)  */
    wasm_exec_env_t    cb_exec_env;  /* отдельный exec_env для timer callback */
    uint32_t           cb_func_idx;  /* индекс callback в WASM indirect table */
    uint32_t           timer_id;     /* user data (pvTimerID из WASM)        */
    uint32_t           wasm_handle;  /* uint32 хэндл, возвращённый в WASM   */
} wasm_timer_ctx_t;

#define MAX_WASM_TIMERS 8
static wasm_timer_ctx_t s_timer_ctx[MAX_WASM_TIMERS];
static TimerHandle_t    s_timer_handles[MAX_WASM_TIMERS];
static bool             s_timer_used[MAX_WASM_TIMERS];

static int alloc_timer_slot(void) {
    for (int i = 0; i < MAX_WASM_TIMERS; i++)
        if (!s_timer_used[i]) { s_timer_used[i] = true; return i; }
    return -1;
}

static void free_timer_slot(int idx) {
    if (idx >= 0 && idx < MAX_WASM_TIMERS) s_timer_used[idx] = false;
}

static int find_timer_slot(uint32_t wasm_handle) {
    for (int i = 0; i < MAX_WASM_TIMERS; i++)
        if (s_timer_used[i] && s_timer_ctx[i].wasm_handle == wasm_handle) return i;
    return -1;
}

/* ── Нативный callback: вызывается FreeRTOS, вызывает WASM ───────────────
 *
 * ПРОБЛЕМА: FreeRTOS timer daemon task имеет маленький стек
 * (configTIMER_TASK_STACK_DEPTH), недостаточный для WAMR интерпретатора.
 * Прямой вызов wasm_runtime_call_indirect() из timer callback → stack overflow.
 *
 * РЕШЕНИЕ: wasm_runtime_spawn_exec_env() создаёт новый exec_env,
 * привязанный к тому же module_inst, но с собственным стеком WASM.
 * Это позволяет вызвать WASM из любого нативного потока безопасно.
 *
 * ВАЖНО: spawn_exec_env НЕ создаёт новый нативный поток — вызов всё равно
 * происходит в потоке таймера. Он только выделяет новый exec_env (стек WASM).
 * Нативный стек timer daemon по-прежнему должен быть достаточным для WAMR.
 *
 * Поэтому configTIMER_TASK_STACK_DEPTH нужно увеличить в sdkconfig, либо
 * диспетчеризировать вызов в отдельную задачу с большим стеком.
 * ─────────────────────────────────────────────────────────────────────────*/
static void native_timer_callback(TimerHandle_t xTimer)
{
    wasm_timer_ctx_t *ctx = (wasm_timer_ctx_t *)pvTimerGetTimerID(xTimer);
    if (!ctx) {
        ESP_LOGE(LOG_TAG, "native_timer_callback: NULL context!");
        return;
    }

    /* Используем отдельный cb_exec_env, созданный при xTimerCreate_native.
     * Он принадлежит только timer callback — нет гонки с основным потоком. */
    uint32_t argv[2] = { ctx->wasm_handle, ctx->timer_id };

    if (!wasm_runtime_call_indirect(ctx->cb_exec_env,
                                    ctx->cb_func_idx,
                                    2, argv))
    {
        const char *exc = wasm_runtime_get_exception(ctx->module_inst);
        ESP_LOGE(LOG_TAG, "WASM timer callback failed: %s", exc ? exc : "unknown");
        wasm_runtime_clear_exception(ctx->module_inst);
    }
}

/* ── native_xTimerCreate ──────────────────────────────────────────────────
 * WASM-сигнатура: uint32_t xTimerCreate_native(const char*, uint32_t,
 *                           uint32_t, uint32_t, uint32_t)
 * NativeSymbol:   "($iiII)i"
 * ─────────────────────────────────────────────────────────────────────────*/
static uint32_t
native_xTimerCreate(wasm_exec_env_t exec_env,
                    const char *name, uint32_t period_ms,
                    uint32_t auto_reload, uint32_t timer_id,
                    uint32_t cb_func_idx)
{
    ESP_LOGI(LOG_TAG, "xTimerCreate_native: name=%s period=%"PRIu32"ms "
             "reload=%"PRIu32" timer_id=0x%08"PRIX32" cb_idx=%"PRIu32,
             name, period_ms, auto_reload, timer_id, cb_func_idx);

    int slot = alloc_timer_slot();
    if (slot < 0) {
        ESP_LOGE(LOG_TAG, "xTimerCreate_native: no free timer slots!");
        return 0;
    }

    wasm_timer_ctx_t *ctx = &s_timer_ctx[slot];
    ctx->module_inst = wasm_runtime_get_module_inst(exec_env);
    ctx->exec_env    = exec_env;
    ctx->cb_func_idx = cb_func_idx;
    ctx->timer_id    = timer_id;
    ctx->wasm_handle = (uint32_t)(slot + 1); /* 1-based: 0 = ошибка */

    /* Создаём отдельный exec_env для вызова WASM из timer callback.
     * МУТОРНОСТЬ: нельзя использовать exec_env основного потока из
     * другого потока (timer daemon) — это гонка данных. Нужен свой
     * exec_env с достаточным стеком WASM (8KB для printf + логики). */
    ctx->cb_exec_env = wasm_runtime_create_exec_env(ctx->module_inst, 8 * 1024);
    if (!ctx->cb_exec_env) {
        ESP_LOGE(LOG_TAG, "xTimerCreate_native: create cb_exec_env failed!");
        free_timer_slot(slot);
        return 0;
    }

    TimerHandle_t ht = xTimerCreate(
        name,
        pdMS_TO_TICKS(period_ms),
        auto_reload ? pdTRUE : pdFALSE,
        (void *)ctx,             /* pvTimerID = контекст моста */
        native_timer_callback
    );

    if (!ht) {
        ESP_LOGE(LOG_TAG, "xTimerCreate_native: xTimerCreate failed!");
        free_timer_slot(slot);
        return 0;
    }

    s_timer_handles[slot] = ht;
    ESP_LOGI(LOG_TAG, "xTimerCreate_native: OK, wasm_handle=%"PRIu32, ctx->wasm_handle);
    return ctx->wasm_handle;
}

/* ── native_xTimerStart / Stop / Delete ───────────────────────────────────
 * NativeSymbol: "(ii)i"
 * ─────────────────────────────────────────────────────────────────────────*/
static uint32_t
native_xTimerStart(wasm_exec_env_t exec_env, uint32_t wasm_handle, uint32_t ticks_wait)
{
    int slot = find_timer_slot(wasm_handle);
    if (slot < 0) { ESP_LOGE(LOG_TAG, "xTimerStart: bad handle %"PRIu32, wasm_handle); return 0; }
    BaseType_t r = xTimerStart(s_timer_handles[slot], (TickType_t)ticks_wait);
    ESP_LOGI(LOG_TAG, "xTimerStart: handle=%"PRIu32" result=%d", wasm_handle, (int)r);
    return (uint32_t)(r == pdPASS ? 1 : 0);
}

static uint32_t
native_xTimerStop(wasm_exec_env_t exec_env, uint32_t wasm_handle, uint32_t ticks_wait)
{
    int slot = find_timer_slot(wasm_handle);
    if (slot < 0) { ESP_LOGE(LOG_TAG, "xTimerStop: bad handle %"PRIu32, wasm_handle); return 0; }
    BaseType_t r = xTimerStop(s_timer_handles[slot], (TickType_t)ticks_wait);
    ESP_LOGI(LOG_TAG, "xTimerStop: handle=%"PRIu32" result=%d", wasm_handle, (int)r);
    return (uint32_t)(r == pdPASS ? 1 : 0);
}

static uint32_t
native_xTimerDelete(wasm_exec_env_t exec_env, uint32_t wasm_handle, uint32_t ticks_wait)
{
    int slot = find_timer_slot(wasm_handle);
    if (slot < 0) { ESP_LOGE(LOG_TAG, "xTimerDelete: bad handle %"PRIu32, wasm_handle); return 0; }
    BaseType_t r = xTimerDelete(s_timer_handles[slot], (TickType_t)ticks_wait);
    ESP_LOGI(LOG_TAG, "xTimerDelete: handle=%"PRIu32" result=%d", wasm_handle, (int)r);
    if (r == pdPASS) {
        /* Освобождаем cb_exec_env при удалении таймера */
        if (s_timer_ctx[slot].cb_exec_env) {
            wasm_runtime_destroy_exec_env(s_timer_ctx[slot].cb_exec_env);
            s_timer_ctx[slot].cb_exec_env = NULL;
        }
        s_timer_handles[slot] = NULL;
        free_timer_slot(slot);
    }
    return (uint32_t)(r == pdPASS ? 1 : 0);
}

/* ── native_vTaskDelay ────────────────────────────────────────────────────
 * NativeSymbol: "(i)"
 * portTICK_PERIOD_MS — нативная константа, недоступна в WASM.
 * ─────────────────────────────────────────────────────────────────────────*/
static void
native_vTaskDelay(wasm_exec_env_t exec_env, uint32_t ms)
{
    (void)exec_env;
    vTaskDelay(pdMS_TO_TICKS(ms));
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Таблица нативных символов
 *
 * Строка сигнатуры: "(" <args> ")" <ret>
 *   i = int32/uint32    I = uint32 (беззнаковый)
 *   $ = const char*     пусто = void
 * ═══════════════════════════════════════════════════════════════════════════ */
static NativeSymbol native_symbols[] = {
    /* CPU / время
     * ()I  — нет параметров, возврат i64 (I=int64 в WAMR)
     * ()i  — нет параметров, возврат i32                   */
    { "get_cpu_cycles",      native_get_cpu_cycles,   "()I",       NULL },
    { "get_cpu_freq_mhz",    native_get_cpu_freq_mhz, "()i",       NULL },
    { "get_time_us",         native_get_time_us,      "()I",       NULL },
    /* FreeRTOS Timer bridge
     * Все параметры — i32 (wasm32: указатели и uint32 = i32).
     * $ = строка (i32 + проверка границ линейной памяти)
     * i = i32 (period_ms, auto_reload, timer_id, cb_func_idx)
     * возврат i = i32 handle                                */
    { "xTimerCreate_native", native_xTimerCreate,     "($iiii)i",  NULL },
    { "xTimerStart_native",  native_xTimerStart,      "(ii)i",     NULL },
    { "xTimerStop_native",   native_xTimerStop,       "(ii)i",     NULL },
    { "xTimerDelete_native", native_xTimerDelete,     "(ii)i",     NULL },
    { "vTaskDelay_native",   native_vTaskDelay,       "(i)",       NULL },
};

/* ═══════════════════════════════════════════════════════════════════════════
 * Вспомогательные функции WAMR
 * ═══════════════════════════════════════════════════════════════════════════ */

static void *
app_instance_main(wasm_module_inst_t module_inst)
{
    const char *exception;
    wasm_application_execute_main(module_inst, 0, NULL);
    if ((exception = wasm_runtime_get_exception(module_inst)))
        printf("%s\n", exception);
    return NULL;
}

/* Загрузить, запустить и выгрузить один WASM-модуль из буфера во flash */
static void run_wasm_from_flash(const uint8_t *flash_start,
                                const uint8_t *flash_end,
                                const char    *label)
{
    char error_buf[128];
    uint32_t size = flash_end - flash_start;

    ESP_LOGI(LOG_TAG, "=== %s: %"PRIu32" bytes ===", label, size);

    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf) {
        ESP_LOGE(LOG_TAG, "%s: malloc failed", label);
        return;
    }
    memcpy(buf, flash_start, size);

    wasm_module_t wasm_module = wasm_runtime_load(buf, size, error_buf, sizeof(error_buf));
    if (!wasm_module) {
        ESP_LOGE(LOG_TAG, "%s: load failed: %s", label, error_buf);
        free(buf);
        return;
    }
    ESP_LOGI(LOG_TAG, "%s: loaded. Free heap: %"PRIu32" bytes",
             label, (uint32_t)esp_get_free_heap_size());

    wasm_module_inst_t inst = wasm_runtime_instantiate(wasm_module,
                                                       16 * 1024, 16 * 1024,
                                                       error_buf, sizeof(error_buf));
    if (!inst) {
        ESP_LOGE(LOG_TAG, "%s: instantiate failed: %s", label, error_buf);
        wasm_runtime_unload(wasm_module);
        free(buf);
        return;
    }

    app_instance_main(inst);

    wasm_runtime_deinstantiate(inst);
    wasm_runtime_unload(wasm_module);
    free(buf);
    ESP_LOGI(LOG_TAG, "%s: done.", label);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * iwasm_main
 * ═══════════════════════════════════════════════════════════════════════════ */
void *
iwasm_main(void *arg)
{
    (void)arg;
    char error_buf[128];
    RuntimeInitArgs init_args;

    /* Инициализация пула слотов таймера */
    memset(s_timer_ctx,     0, sizeof(s_timer_ctx));
    memset(s_timer_handles, 0, sizeof(s_timer_handles));
    memset(s_timer_used,    0, sizeof(s_timer_used));

    /* Настройка аллокатора */
    memset(&init_args, 0, sizeof(RuntimeInitArgs));
    init_args.gc_heap_size = 320 * 1024;
#if WASM_ENABLE_GLOBAL_HEAP_POOL == 0
    init_args.mem_alloc_type = Alloc_With_Allocator;
    init_args.mem_alloc_option.allocator.malloc_func  = (void *)os_malloc;
    init_args.mem_alloc_option.allocator.realloc_func = (void *)os_realloc;
    init_args.mem_alloc_option.allocator.free_func    = (void *)os_free;
#else
#error The usage of a global heap pool is not implemented yet for esp-idf.
#endif

    ESP_LOGI(LOG_TAG, "Initialize WASM runtime");
    if (!wasm_runtime_full_init(&init_args)) {
        ESP_LOGE(LOG_TAG, "Init runtime failed.");
        return NULL;
    }

    /* Регистрация нативных функций — ДО wasm_runtime_load! */
    if (!wasm_runtime_register_natives("env", native_symbols,
                                       sizeof(native_symbols) / sizeof(NativeSymbol))) {
        ESP_LOGE(LOG_TAG, "Register natives failed!");
        wasm_runtime_destroy();
        return NULL;
    }
    ESP_LOGI(LOG_TAG, "Registered %d native symbols",
             (int)(sizeof(native_symbols) / sizeof(NativeSymbol)));

#if WASM_ENABLE_INTERP != 0
    /* ── test_simple.wasm ── */
    run_wasm_from_flash(test_simple_wasm_start, test_simple_wasm_end,
                        "test_simple.wasm (interpreter)");
#endif

    /* ── test_second.wasm: демо таймерного callback ── */
    run_wasm_from_flash(test_second_wasm_start, test_second_wasm_end,
                        "test_second.wasm (timer callback demo)");

#if WASM_ENABLE_AOT != 0
    /* ── AOT ── */
    {
        ESP_LOGI(LOG_TAG, "=== AOT ===");
        wasm_module_t wasm_module = wasm_runtime_load(
            (uint8_t *)wasm_test_file_aot, sizeof(wasm_test_file_aot),
            error_buf, sizeof(error_buf));
        if (!wasm_module) {
            ESP_LOGE(LOG_TAG, "AOT load failed: %s", error_buf);
        } else {
            wasm_module_inst_t inst = wasm_runtime_instantiate(
                wasm_module, 16 * 1024, 16 * 1024, error_buf, sizeof(error_buf));
            if (!inst) {
                ESP_LOGE(LOG_TAG, "AOT instantiate failed: %s", error_buf);
            } else {
                app_instance_main(inst);
                wasm_runtime_deinstantiate(inst);
            }
            wasm_runtime_unload(wasm_module);
        }
    }
#endif

    ESP_LOGI(LOG_TAG, "Destroy WASM runtime");
    wasm_runtime_destroy();
    return NULL;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * app_main
 * ═══════════════════════════════════════════════════════════════════════════ */
void
app_main(void)
{
    pthread_t t;
    int res;

    pthread_attr_t tattr;
    pthread_attr_init(&tattr);
    pthread_attr_setdetachstate(&tattr, PTHREAD_CREATE_JOINABLE);
    pthread_attr_setstacksize(&tattr, IWASM_MAIN_STACK_SIZE);

    res = pthread_create(&t, &tattr, iwasm_main, (void *)NULL);
    assert(res == 0);

    res = pthread_join(t, NULL);
    assert(res == 0);

    ESP_LOGI(LOG_TAG, "Exiting...");
}
