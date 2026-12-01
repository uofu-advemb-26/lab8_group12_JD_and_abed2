#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include <can2040.h>
#include <hardware/regs/intctrl.h>
#include <stdio.h>
#include <pico/stdlib.h>

#define IS_BABBLER 1

#define BABBLE_ID       0x010
#define PERIODIC_ID     0x300
#define PERIOD_MS       100   // periodic node: 10 frames per second
#define BABBLE_DELAY_US 0     // busy-wait between babbled frames; increase this

#if IS_BABBLER
#define MY_ID   BABBLE_ID
#define MY_NAME "BABBLER"
#else
#define MY_ID   PERIODIC_ID
#define MY_NAME "PERIODIC"
#endif

static struct can2040 cbus;
static QueueHandle_t msgs;

// Counters. Written by one task/IRQ, read by status_task.
static volatile uint32_t rx_babble, rx_periodic, rx_other;  // frames received per ID
static volatile uint32_t rx_dropped;     // our FreeRTOS queue was full
static volatile uint32_t tx_queue_full;  // can2040's 4-slot TX queue was full

// Runs INSIDE the PIO interrupt: keep it short, never block, never printf
static void can2040_cb(struct can2040 *cd, uint32_t notify, struct can2040_msg *msg)
{
    if (notify == CAN2040_NOTIFY_RX) {
        BaseType_t woken = pdFALSE;
        // FromISR version: returns immediately and drops the frame if the queue is full
        if (xQueueSendToBackFromISR(msgs, msg, &woken) != pdPASS)
            rx_dropped++;
        // If that woke rx_task, switch to it as soon as the IRQ returns.
        portYIELD_FROM_ISR(woken);
    }
}

void tx_task(__unused void *params)
{
    struct can2040_msg msg = {0};
    msg.id = MY_ID;
    msg.dlc = 8;
    uint32_t count = 0;
    for (;;) {
#if IS_BABBLER
        // Keep can2040's transmit queue full so the bus never goes idle.
        if (can2040_check_transmit(&cbus)) {
            msg.data32[0] = count++;
            can2040_transmit(&cbus, &msg);
#if BABBLE_DELAY_US > 0
            busy_wait_us_32(BABBLE_DELAY_US);  // CPU spins, does NOT yield
#endif
        }
#else
        msg.data32[0] = count++;
        if (can2040_transmit(&cbus, &msg) < 0)
            tx_queue_full++;  // previous frames still stuck waiting for the bus
        vTaskDelay(pdMS_TO_TICKS(PERIOD_MS));
#endif
    }
}

static void PIOx_IRQHandler(void)
{
    can2040_pio_irq_handler(&cbus);
}

void canbus_setup(void)
{
    uint32_t pio_num = 0;
    uint32_t sys_clock = 125000000, bitrate = 500000;
    uint32_t gpio_rx = 4, gpio_tx = 5;

    // Setup canbus
    can2040_setup(&cbus, pio_num);
    can2040_callback_config(&cbus, can2040_cb);

    // Enable irqs
    irq_set_exclusive_handler(PIO0_IRQ_0, PIOx_IRQHandler);
    irq_set_priority(PIO0_IRQ_0, PICO_DEFAULT_IRQ_PRIORITY - 1);
    irq_set_enabled(PIO0_IRQ_0, 1);

    // Start canbus
    can2040_start(&cbus, sys_clock, bitrate, gpio_rx, gpio_tx);
}

// Normal thread: counts received frames by ID. Too many frames to printf each one.
void rx_task(__unused void *params)
{
    struct can2040_msg msg;
    for (;;) {  // a FreeRTOS task must never return
        xQueueReceive(msgs, &msg, portMAX_DELAY);  // sleeps until a frame arrives
        uint32_t id = msg.id & 0x7ff;
        if (id == BABBLE_ID)
            rx_babble++;
        else if (id == PERIODIC_ID)
            rx_periodic++;
        else
            rx_other++;
    }
}

// Once a second, print how many frames per second went out and came in.
//   tx_ok/s       our frames that won the bus and were ACKed
//   tx_try/s      transmit attempts (includes lost arbitrations)
//   rx 0x010/s    babbler frames received
//   rx 0x300/s    periodic frames received
void status_task(__unused void *params)
{
    struct can2040_stats s;
    uint32_t last_ok = 0, last_try = 0, last_b = 0, last_p = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        can2040_get_statistics(&cbus, &s);
        uint32_t b = rx_babble, p = rx_periodic;
        printf("[%s id=0x%03x delay=%dus] tx_ok/s=%lu tx_try/s=%lu | "
               "rx 0x010/s=%lu rx 0x300/s=%lu | txq_full=%lu rx_drop=%lu err=%lu\n",
               MY_NAME, MY_ID, BABBLE_DELAY_US,
               s.tx_total - last_ok, s.tx_attempt - last_try,
               b - last_b, p - last_p,
               tx_queue_full, rx_dropped, s.parse_error);
        last_ok = s.tx_total; last_try = s.tx_attempt;
        last_b = b; last_p = p;
    }
}

int main(void)
{
    stdio_init_all();

    // Create the queue BEFORE starting CAN, so the callback never sees a NULL queue.
    msgs = xQueueCreate(64, sizeof(struct can2040_msg));
    canbus_setup();

    // rx/status run at a HIGHER priority than tx, so the babbler's busy loop
    // can't starve them. tx_task only runs when they're both sleeping.
    xTaskCreate(rx_task, "RX", configMINIMAL_STACK_SIZE * 4, NULL,
                tskIDLE_PRIORITY + 2UL, NULL);
    xTaskCreate(status_task, "Status", configMINIMAL_STACK_SIZE * 4, NULL,
                tskIDLE_PRIORITY + 2UL, NULL);
    xTaskCreate(tx_task, "TX", configMINIMAL_STACK_SIZE * 4, NULL,
                tskIDLE_PRIORITY + 1UL, NULL);
    vTaskStartScheduler();  // never returns
    return 0;
}
