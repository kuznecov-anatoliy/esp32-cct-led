// LEDC: только low-speed режим, один общий таймер, явный источник PLL 80 МГц
// (§8.1). Все таймеры ESP32-C6 делят один источник тактирования.

#include "cct_pwm.h"

#include <inttypes.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "soc/soc_caps.h"

#include "cct_gamma.h"

static const char *TAG = "pwm";

#define PWM_SPEED_MODE LEDC_LOW_SPEED_MODE
#define PWM_TIMER LEDC_TIMER_0
#define PWM_BITS_MIN 8

static uint32_t s_gamma[CCT_GAMMA_LEVELS];
static pwm_info_t s_info;
static uint32_t s_duty_warm;
static uint32_t s_duty_cool;
static bool s_ready;

void pwm_prepare_pins(void)
{
    // До инициализации LEDC выводы уже должны быть выходами в нуле: между
    // подачей питания и app_main они в Hi-Z, и внешний pull-down 4,7–10 кОм
    // (§5.1) удерживает затвор закрытым. Здесь мы принимаем эстафету.
    //
    // gpio_config() для этого не подходит: с IDF v5.3 он помечает вывод как
    // занятый (esp_gpio_reserve), и следующий ledc_channel_config() пишет
    // «GPIO n is not usable, maybe conflict with others» — хотя конфликта нет,
    // это тот же самый вывод. gpio_set_direction() настраивает ровно то же
    // (функция IOMUX + выход), но без резервирования, и владельцем остаётся LEDC.
    //
    // Уровень пишется до включения выхода, чтобы не было импульса.
    gpio_set_level((gpio_num_t)PWM_GPIO_WARM, 0);
    gpio_set_level((gpio_num_t)PWM_GPIO_COOL, 0);
    ESP_ERROR_CHECK(gpio_set_direction((gpio_num_t)PWM_GPIO_WARM, GPIO_MODE_OUTPUT));
    ESP_ERROR_CHECK(gpio_set_direction((gpio_num_t)PWM_GPIO_COOL, GPIO_MODE_OUTPUT));
}

static esp_err_t pwm_timer_config(uint8_t bits)
{
    const ledc_timer_config_t timer = {
        .speed_mode = PWM_SPEED_MODE,
        .duty_resolution = (ledc_timer_bit_t)bits,
        .timer_num = PWM_TIMER,
        .freq_hz = s_info.freq_hz,
        // Источник задаётся ЯВНО (§8.1): при LEDC_AUTO_CLK драйвер может выбрать
        // XTAL 40 МГц, и допустимая разрядность падает на 1 бит (§8.2).
        .clk_cfg = LEDC_USE_PLL_DIV_CLK,
    };
    return ledc_timer_config(&timer);
}

static esp_err_t pwm_channel_config(int gpio_num, ledc_channel_t channel)
{
    const ledc_channel_config_t conf = {
        .gpio_num = gpio_num,
        .speed_mode = PWM_SPEED_MODE,
        .channel = channel,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = PWM_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    return ledc_channel_config(&conf);
}

esp_err_t pwm_init(uint32_t freq_hz, uint8_t bits, bool gamma_on)
{
    if (freq_hz == 0u) {
        return ESP_ERR_INVALID_ARG;
    }
    s_info.freq_hz = freq_hz;
    s_info.gamma_on = gamma_on;
    s_info.res_reduced = false;

    // §8.2 п.2: значение выше аппаратного предела отклоняется, выше допустимого
    // для выбранной частоты — снижается автоматически.
    uint8_t use_bits = bits;
    if (use_bits > SOC_LEDC_TIMER_BIT_WIDTH) {
        ESP_LOGW(TAG, "res %u exceeds hw limit %d", (unsigned)use_bits, SOC_LEDC_TIMER_BIT_WIDTH);
        use_bits = SOC_LEDC_TIMER_BIT_WIDTH;
        s_info.res_reduced = true;
    }
    const uint8_t max_bits = gamma_max_bits(freq_hz, CCT_LEDC_CLOCK_HZ, SOC_LEDC_TIMER_BIT_WIDTH);
    if (use_bits > max_bits) {
        ESP_LOGW(TAG, "res reduced to %u (freq=%" PRIu32 " Hz allows at most %u bits)", (unsigned)max_bits,
                 freq_hz, (unsigned)max_bits);
        use_bits = max_bits;
        s_info.res_reduced = true;
    }
    if (use_bits < PWM_BITS_MIN) {
        ESP_LOGW(TAG, "res %u below minimum, using %d", (unsigned)use_bits, PWM_BITS_MIN);
        use_bits = PWM_BITS_MIN;
        s_info.res_reduced = true;
    }

    // Трекеры скважности обнуляются ДО записи в LEDC: ledc_channel_config()
    // выставляет duty = 0, и если второй канал не сконфигурируется, приложение
    // не должно думать, что канал всё ещё на прежнем уровне (иначе следующий
    // pwm_apply_level() не перезапишет его и канал останется тёмным).
    s_duty_warm = 0;
    s_duty_cool = 0;

    esp_err_t err = pwm_timer_config(use_bits);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config failed: %s", esp_err_to_name(err));
        return err;
    }
    if ((err = pwm_channel_config(PWM_GPIO_WARM, LEDC_CHANNEL_0)) != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config(warm) failed: %s", esp_err_to_name(err));
        return err;
    }
    if ((err = pwm_channel_config(PWM_GPIO_COOL, LEDC_CHANNEL_1)) != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config(cool) failed: %s", esp_err_to_name(err));
        return err;
    }

    s_info.bits = use_bits;
    gamma_build(s_gamma, use_bits, gamma_on);
    s_ready = true;

    // §18 п.2 требует в лог фактический источник тактирования. Прямого геттера
    // источника в driver/ledc.h нет, но ledc_get_freq() читает делители из
    // регистров: расхождение с запрошенной частотой означало бы, что драйвер
    // взял другой источник.
    s_info.actual_hz = ledc_get_freq(PWM_SPEED_MODE, PWM_TIMER);
    ESP_LOGI(TAG, "clk=pll80m req=%" PRIu32 " actual=%" PRIu32 " bits=%u gamma=%d", freq_hz,
             s_info.actual_hz, (unsigned)use_bits, (int)gamma_on);
    if (s_info.actual_hz != freq_hz) {
        ESP_LOGW(TAG, "actual freq %" PRIu32 " differs from requested %" PRIu32, s_info.actual_hz,
                 freq_hz);
    }
    return ESP_OK;
}

void pwm_apply_level(int32_t warm_pm, int32_t cool_pm)
{
    if (!s_ready) {
        // До pwm_init() канал не должен светиться ни при каких условиях.
        return;
    }
    const uint32_t warm = gamma_lookup(s_gamma, warm_pm);
    const uint32_t cool = gamma_lookup(s_gamma, cool_pm);

    if (warm != s_duty_warm) {
        ledc_set_duty(PWM_SPEED_MODE, LEDC_CHANNEL_0, warm);
        ledc_update_duty(PWM_SPEED_MODE, LEDC_CHANNEL_0);
        s_duty_warm = warm;
    }
    if (cool != s_duty_cool) {
        ledc_set_duty(PWM_SPEED_MODE, LEDC_CHANNEL_1, cool);
        ledc_update_duty(PWM_SPEED_MODE, LEDC_CHANNEL_1);
        s_duty_cool = cool;
    }
}

void pwm_force_zero(void)
{
    if (!s_ready) {
        gpio_set_level((gpio_num_t)PWM_GPIO_WARM, 0);
        gpio_set_level((gpio_num_t)PWM_GPIO_COOL, 0);
        return;
    }
    ledc_set_duty(PWM_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(PWM_SPEED_MODE, LEDC_CHANNEL_0);
    ledc_set_duty(PWM_SPEED_MODE, LEDC_CHANNEL_1, 0);
    ledc_update_duty(PWM_SPEED_MODE, LEDC_CHANNEL_1);
    s_duty_warm = 0;
    s_duty_cool = 0;
}

const pwm_info_t *pwm_info(void)
{
    return &s_info;
}

uint32_t pwm_duty(int channel)
{
    return (channel == PWM_CHANNEL_COOL) ? s_duty_cool : s_duty_warm;
}
