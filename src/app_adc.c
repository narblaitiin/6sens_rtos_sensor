/*
 * Copyright (c) 2025
 * Regis Rousseau
 * Univ Lyon, INSA Lyon, Inria, CITI, EA3720
 * SPDX-License-Identifier: Apache-2.0
 */

 //  ========== includes ===================================================================
#include "app_adc.h"
#include "app_sta_lta_tx.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <errno.h>

#include "config.h" // for log level
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(adc);

//  ========== globals =====================================================================
// ADC buffer to store raw ADC readings
static uint16_t ring_buffer[ADC_BUFFER_SIZE];
static uint32_t sampling_rate_ms = SAMPLING_RATE_MS;
/* Samples are local to each caller; setup/read are serialized on the SAADC. */
K_MUTEX_DEFINE(adc_lock);
K_MUTEX_DEFINE(battery_lock);
static const struct gpio_dt_spec battery_enable =
    GPIO_DT_SPEC_GET(DT_NODELABEL(vbatt), power_gpios);
static bool battery_gpio_initialized;
static bool stop_sampling = false;

// ADC channel configuration obtained from the device tree
#define DT_SPEC_AND_COMMA(node_id, prop, idx) \
    ADC_DT_SPEC_GET_BY_IDX(node_id, idx),

static const struct adc_dt_spec adc_channels[] = {
    DT_FOREACH_PROP_ELEM(DT_PATH(zephyr_user), io_channels,
                         DT_SPEC_AND_COMMA)
};

// define a stack for the ADC thread, with a size of 1024 bytes
K_THREAD_STACK_DEFINE(adc_stack, 1024);

// structure to hold ADC thread data
struct k_thread adc_thread_data;

// mutex to manage concurrent access to the ADC ring buffer
K_MUTEX_DEFINE(buffer_lock);

// mutex to manage access to buffers when retrieving ADC data
K_MUTEX_DEFINE(get_buffer_lock);

// semaphore to signal when new ADC data is available
K_SEM_DEFINE(data_ready_sem, 0, 1);

// semaphore to signal sampling rate change
K_SEM_DEFINE(rate_change_sem, 0, 1);

// index to track the head of the ring buffer
int ring_head = 0;

// nonlinear mapping via lookup table
// source: https://www.jackery.com/blogs/knowledge/battery-voltage-chart
static const struct {
        float voltage;
        uint8_t percent;
} soc_table[] = {
    {4.20f, 100},
    {4.05f,  90},
    {3.95f,  80},
    {3.85f,  70},
    {3.80f,  60},
    {3.75f,  50},
    {3.70f,  40},
    {3.65f,  30},
    {3.55f,  20},
    {3.40f,  10},
    {3.00f,   0}
};

//  ========== app_adc_read_ch =============================================================
int app_adc_read_ch(size_t ch, int16_t *sample)
{
    if (ch >= ARRAY_SIZE(adc_channels) || sample == NULL) {
        return -EINVAL;
    }
    const struct adc_dt_spec *spec = &adc_channels[ch];
    if (!adc_is_ready_dt(spec)) {
        return -ENODEV;
    }

    /* Hold the lock across both channel setup and conversion. */
    k_mutex_lock(&adc_lock, K_FOREVER);
    int err = adc_channel_setup_dt(spec);
    struct adc_sequence sequence = {
        .buffer = sample,
        .buffer_size = sizeof(*sample),
    };
    if (err == 0) {
        err = adc_sequence_init_dt(spec, &sequence);
    }
    if (err == 0) {
        err = adc_read(spec->dev, &sequence);
    }
    k_mutex_unlock(&adc_lock);
    return err;
}

/* Called with battery_lock held; configure EN_BAT low only once. */
static int battery_gpio_init(void)
{
    if (battery_gpio_initialized) {
        return 0;
    }
    if (!gpio_is_ready_dt(&battery_enable)) {
        return -ENODEV;
    }
    int err = gpio_pin_configure_dt(&battery_enable, GPIO_OUTPUT_INACTIVE);
    if (err == 0) {
        battery_gpio_initialized = true;
    }
    return err;
}

int app_adc_init(void)
{
    k_mutex_lock(&battery_lock, K_FOREVER);
    int err = battery_gpio_init();
    k_mutex_unlock(&battery_lock);
    for (size_t i = 0; err == 0 && i < ARRAY_SIZE(adc_channels); ++i) {
        if (!adc_is_ready_dt(&adc_channels[i])) {
            err = -ENODEV;
        }
    }
    return err;
}

// Convert battery voltage in mV to battery level (0% to 100%) 
uint8_t mv_to_batlevel(int v_bat) {
    // convert to volts
    float vbat = v_bat / 1000.0f;  

    // convert to volts for lookup
    uint8_t soc = 0;
    if (vbat >= soc_table[0].voltage) {
        soc = 100;
    } else if (vbat <= soc_table[sizeof(soc_table)/sizeof(soc_table[0]) - 1].voltage) {
        soc = 0;
    } else {
        for (int i = 0; i < (int)(sizeof(soc_table)/sizeof(soc_table[0]) - 1); i++) {
            float v1 = soc_table[i].voltage;
            float v2 = soc_table[i+1].voltage;
            if (vbat <= v1 && vbat >= v2) {
                float p1 = soc_table[i].percent;
                float p2 = soc_table[i+1].percent;
                soc = (uint8_t)(p1 + (vbat - v1)*(p2 - p1)/(v2 - v1));
                break;
            }
        }
    }

    return soc;
}

//  ========== app_adc_get_bat =============================================================
int16_t app_adc_get_bat(void)
{
    int16_t raw;
    int32_t millivolts = 0;
    k_mutex_lock(&battery_lock, K_FOREVER);
    int err = battery_gpio_init();
    if (err != 0) {
        k_mutex_unlock(&battery_lock);
        return err;
    }

    err = gpio_pin_set_dt(&battery_enable, 1);
    if (err == 0) {
        /* Do not hold adc_lock while the divider settles: acquisition of
         * the geophone can continue during this delay.
         */
        k_usleep(DT_PROP(DT_NODELABEL(vbatt), power_on_sample_delay_us));
        /* Discard the first conversion after enabling the divider. */
        err = app_adc_read_ch(1, &raw);
        if (err == 0) {
            err = app_adc_read_ch(1, &raw);
        }
        if (err == 0) {
            millivolts = MAX(raw, 0);
            err = adc_raw_to_millivolts_dt(&adc_channels[1], &millivolts);
        }
    }

    /* Always switch the divider off, including on an ADC failure. */
    int off_err = gpio_pin_set_dt(&battery_enable, 0);
    k_mutex_unlock(&battery_lock);
    if (off_err != 0) {
        LOG_ERR("Could not disable EN_BAT: %d", off_err);
    }
    if (err != 0 || off_err != 0) {
        return err != 0 ? err : off_err;
    }

    /* R204 = R205 = 1 Mohm: measured voltage is VBAT / 2. */
    return (int16_t)((int64_t)millivolts * DIVIDER_RATIO_NUM / DIVIDER_RATIO_DEN);
}

// //  ========== adc_thread ===============================================================
void app_adc_thread(void *arg1, void *arg2, void *arg3)
{
    while (!stop_sampling) {
        int16_t sample;
        if (app_adc_read_ch(0, &sample) == 0) {
            
            k_mutex_lock(&buffer_lock, K_FOREVER);

            int32_t v_adc = MAX(sample, 0);
            int err = adc_raw_to_millivolts_dt(&adc_channels[0], &v_adc);
            if (err != 0) {
                k_mutex_unlock(&buffer_lock);
                LOG_ERR("ADC conversion to millivolts failed: %d", err);
                k_sleep(K_MSEC(sampling_rate_ms));
                continue;
            }
            //printk("convert voltage AIN0: %d mV\n", v_adc);
            
            ring_buffer[ring_head] = v_adc;
            ring_head = (ring_head + 1) % ADC_BUFFER_SIZE;
            k_mutex_unlock(&buffer_lock);
            k_sem_give(&data_ready_sem);
        } else {
            LOG_ERR("failed to read ADC sequence");
        }

        // check for a rate change signals
        if (k_sem_take(&rate_change_sem, K_NO_WAIT) == 0) {
            LOG_INF("sampling rate updated to %d ms", sampling_rate_ms);
            k_sem_reset(&rate_change_sem);  // reset semaphore count
        }
        k_sleep(K_MSEC(sampling_rate_ms));
    }
}

//  ========== app_adc_sampling_start ======================================================
// start the ADC sampling thread
// the thread reads data from the ADC and stores it in a ring buffer
void app_adc_sampling_start(void)
{
    stop_sampling = false;
    k_thread_create(&adc_thread_data, adc_stack, K_THREAD_STACK_SIZEOF(adc_stack),
                    app_adc_thread, NULL, NULL, NULL,
                    PRIORITY_ADC, 0, K_NO_WAIT); // priority 2 (higher than LTA)
}

//  ========== app_adc_sampling_stop =======================================================
// stop ADC sampling thread
void app_adc_sampling_stop(void)
{
    stop_sampling = true;
    k_sem_give(&rate_change_sem); // wake if sleeping
    k_thread_join(&adc_thread_data, K_FOREVER);
}

//  ========== app_adc_get_buffer ==========================================================
// copie a portion of the ADC ring buffer to a user-supplied buffer.
// use a mutex to ensure thread-safe access
void app_adc_get_buffer(uint16_t *dest, size_t size, int32_t offset)
{
    if (!dest || size == 0 || size > ADC_BUFFER_SIZE) {
        LOG_ERR("adc_get_buffer: invalid params (size=%zu)", size);
        return;
    }

    // handle negative offsets by wrapping them around the buffer
    int start_index = (ring_head + offset + ADC_BUFFER_SIZE) % ADC_BUFFER_SIZE;

    k_mutex_lock(&buffer_lock, K_FOREVER);

    for (size_t i = 0; i < size; i++) {
        dest[i] = ring_buffer[(start_index + i) % ADC_BUFFER_SIZE];
        // printk("dest[%zu] = ring_buffer[%d] = %d\n", i, (start_index + i) % ADC_BUFFER_SIZE, dest[i]);
    }
    k_mutex_unlock(&buffer_lock);
}

//  ========== app_adc_set_sampling_rate ===================================================
void app_adc_set_sampling_rate(uint32_t rate_ms)
{
    sampling_rate_ms = rate_ms;
    k_sem_give(&rate_change_sem);
    // signal the thread about the rate change
    k_sem_give(&rate_change_sem);
    LOG_INF("sampling rate set to %d ms", rate_ms);
}
