/*
 * fantilator.ino
 *
 * Speed control and ARGB lighting for a 4-pin PWM fan on an Arduino Uno.
 * Needs the FastLED library.
 *
 * Wiring:
 *   Fan pin 1 (GND)   -> Uno GND and supply GND
 *   Fan pin 2 (+12 V) -> 12 V supply
 *   Fan pin 3 (tach)  -> Uno D2
 *   Fan pin 4 (PWM)   -> Uno D9
 *   ARGB +5 V         -> Uno 5V
 *   ARGB data         -> Uno D6
 *   ARGB GND          -> Uno GND
 *   LED mode button   -> between Uno D4 and GND
 *   Fan speed button  -> between Uno D5 and GND
 *
 * Usage:
 *   LED mode button: short press for the next LED mode, long press for
 *   the next brightness level.
 *   Fan speed button adds 10 % duty, and wraps from 100 % to 0 %.
 *   The serial monitor at 9600 baud also accepts a duty value between
 *   0 and 100 followed by a newline.
 *   The last duty, LED mode and brightness are kept in EEPROM across
 *   power cycles.
 */

#include <EEPROM.h>
#include <FastLED.h>

#define FAN_PWM_PIN                 9
#define FAN_TACH_PIN                2

/* Timer1 phase correct PWM: 16 MHz / (2 * 320) = 25 kHz */
#define FAN_PWM_TOP                 320

#define FAN_TACH_PULSES_PER_REV     2
#define FAN_DEFAULT_DUTY_PERCENT    30
#define FAN_DUTY_STEP_PERCENT       10
#define FAN_REPORT_PERIOD_MS        1000UL

#define LED_DATA_PIN                6

/* Must match the real LED count, or moving modes show a dark gap */
#define LED_PIXEL_COUNT             12

/* Keeps the load on the Uno 5 V regulator low */
#define LED_SUPPLY_MILLIVOLTS       5000
#define LED_CURRENT_LIMIT_MA        150

#define LED_UPDATE_PERIOD_MS        30UL
#define LED_DEFAULT_MODE            0

#define LED_BRIGHTNESS_LEVEL_COUNT      5
#define LED_DEFAULT_BRIGHTNESS_INDEX    4

/* One rainbow spread over the whole ring */
#define LED_HUE_STEP_PER_PIXEL      (256 / LED_PIXEL_COUNT)

/* Hue is the high byte of the phase: full colour turn in about 25 s */
#define LED_HUE_PHASE_STEP          77

/* Ring position is the high bits of the phase: one turn in about 2 s */
#define LED_SPIN_PHASE_STEP         980

#define LED_BREATHING_MIN_LEVEL     20
#define LED_LOADING_GAP_PIXELS      3

#define BUTTON_COUNT                2
#define BUTTON_INDEX_LED_MODE       0
#define BUTTON_INDEX_FAN_SPEED      1
#define BUTTON_LED_MODE_PIN         4
#define BUTTON_FAN_SPEED_PIN        5
#define BUTTON_DEBOUNCE_MS          30UL
#define BUTTON_LONG_PRESS_MS        600UL

#define BUTTON_EVENT_NONE           0
#define BUTTON_EVENT_PRESS          1
#define BUTTON_EVENT_SHORT_RELEASE  2
#define BUTTON_EVENT_LONG_HOLD      3

/* A frame blocks interrupts for under 1 ms, one byte time at this rate */
#define SERIAL_BAUD_RATE            9600

/* Settings block, layout version 3. Change the magic with the layout
 * or with the LED mode order. */
#define SETTINGS_MAGIC                      0xF3
#define SETTINGS_ADDRESS_MAGIC              0
#define SETTINGS_ADDRESS_DUTY               1
#define SETTINGS_ADDRESS_LED_MODE           2
#define SETTINGS_ADDRESS_LED_BRIGHTNESS     3

typedef void (*led_render_function)(void);

static volatile uint16_t fan_tach_pulse_count = 0;
static uint8_t fan_duty_percent = 0;
static uint32_t fan_report_last_ms = 0;

static CRGB led_pixels[LED_PIXEL_COUNT];
static uint8_t led_mode = LED_DEFAULT_MODE;
static uint16_t led_frame_count = 0;
static uint16_t led_hue_phase = 0;
static uint16_t led_spin_phase = 0;
static bool led_redraw_pending = true;
static uint32_t led_update_last_ms = 0;

/* About 10, 25, 45, 70 and 100 % */
static const uint8_t led_brightness_levels[LED_BRIGHTNESS_LEVEL_COUNT] =
{
    26, 64, 115, 178, 255
};

static uint8_t led_brightness_index = LED_DEFAULT_BRIGHTNESS_INDEX;

static const uint8_t button_pins[BUTTON_COUNT] =
{
    BUTTON_LED_MODE_PIN,
    BUTTON_FAN_SPEED_PIN
};

static bool button_raw_pressed[BUTTON_COUNT];
static bool button_stable_pressed[BUTTON_COUNT];
static uint32_t button_raw_change_ms[BUTTON_COUNT];
static uint32_t button_press_start_ms[BUTTON_COUNT];
static bool button_long_hold_reported[BUTTON_COUNT];

/****************************************************************************
 * Fan
 ****************************************************************************/

static void fan_tach_isr(void)
{
    fan_tach_pulse_count++;
}

static void fan_pwm_init(void)
{
    pinMode(FAN_PWM_PIN, OUTPUT);

    /* Mode 10: phase correct PWM, TOP in ICR1, no prescaler, OC1A active */
    TCCR1A = _BV(COM1A1) | _BV(WGM11);
    TCCR1B = _BV(WGM13) | _BV(CS10);
    ICR1 = FAN_PWM_TOP;
    OCR1A = 0;
}

static void fan_set_duty(uint8_t percent)
{
    if (percent > 100)
    {
        percent = 100;
    }

    fan_duty_percent = percent;
    OCR1A = (uint16_t)(((uint32_t)percent * FAN_PWM_TOP) / 100);
}

/****************************************************************************
 * LED helpers
 ****************************************************************************/

static uint8_t led_hue(void)
{
    return (uint8_t)(led_hue_phase >> 8);
}

/* Pixel under the spinning phase, shifted by offset / 256 of a turn */
static uint8_t led_spin_pixel(uint8_t offset)
{
    uint16_t phase;

    phase = led_spin_phase + ((uint16_t)offset << 8);
    return (uint8_t)(((uint32_t)phase * LED_PIXEL_COUNT) >> 16);
}

/* Pixels from the spinning head back to the given pixel */
static uint8_t led_spin_distance(uint8_t index)
{
    return (uint8_t)((index + LED_PIXEL_COUNT - led_spin_pixel(0)) % LED_PIXEL_COUNT);
}

/* Sine sweep over the ring for the given angle */
static uint8_t led_wave_pixel(uint8_t angle)
{
    return (uint8_t)(((uint16_t)sin8(angle) * LED_PIXEL_COUNT) >> 8);
}

/* Sine brightness, a larger step breathes faster */
static uint8_t led_breath_level(uint8_t step)
{
    uint8_t angle;

    angle = (uint8_t)(led_frame_count * step);
    return qadd8(LED_BREATHING_MIN_LEVEL,
                 scale8(sin8(angle), 255 - LED_BREATHING_MIN_LEVEL));
}

/* Spreads one palette turn over the ring, starting at start_index */
static void led_draw_palette(const TProgmemRGBPalette16 &source,
                             uint8_t start_index, uint8_t brightness)
{
    CRGBPalette16 palette;
    uint8_t index;
    uint8_t color_index;

    palette = source;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        color_index = (uint8_t)(start_index + index * LED_HUE_STEP_PER_PIXEL);
        led_pixels[index] = ColorFromPalette(palette, color_index, brightness, LINEARBLEND);
    }
}

/* Picks palette colours from a noise field drifting in time */
static void led_draw_noise_palette(const TProgmemRGBPalette16 &source,
                                   uint8_t pixel_scale, uint8_t time_scale)
{
    CRGBPalette16 palette;
    uint8_t index;
    uint8_t color_index;

    palette = source;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        color_index = inoise8((uint16_t)(index * pixel_scale),
                              (uint16_t)(led_frame_count * time_scale));
        led_pixels[index] = ColorFromPalette(palette, color_index, 255, LINEARBLEND);
    }
}

/* Lights every third pixel, rainbow coloured when requested */
static void led_draw_chase(bool is_rainbow)
{
    uint8_t index;
    uint8_t offset;
    uint8_t hue;

    offset = (uint8_t)((led_frame_count / 4) % 3);

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        hue = led_hue();

        if (is_rainbow)
        {
            hue = (uint8_t)(hue + index * LED_HUE_STEP_PER_PIXEL);
        }

        if ((index + offset) % 3 == 0)
        {
            led_pixels[index] = CHSV(hue, 255, 255);
        }
        else
        {
            led_pixels[index] = CRGB::Black;
        }
    }
}

/****************************************************************************
 * LED animated modes
 ****************************************************************************/

static void led_render_rainbow(void)
{
    fill_rainbow(led_pixels, LED_PIXEL_COUNT, led_hue(), LED_HUE_STEP_PER_PIXEL);
}

static void led_render_pastel_rainbow(void)
{
    uint8_t index;
    uint8_t hue;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        hue = (uint8_t)(led_hue() + index * LED_HUE_STEP_PER_PIXEL);
        led_pixels[index] = CHSV(hue, 150, 255);
    }
}

static void led_render_color_cycle(void)
{
    fill_solid(led_pixels, LED_PIXEL_COUNT, CHSV(led_hue(), 255, 255));
}

static void led_render_breathing(void)
{
    fill_solid(led_pixels, LED_PIXEL_COUNT, CHSV(led_hue(), 255, led_breath_level(2)));
}

static void led_render_rainbow_breathing(void)
{
    uint8_t index;
    uint8_t hue;
    uint8_t level;

    level = led_breath_level(2);

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        hue = (uint8_t)(led_hue() + index * LED_HUE_STEP_PER_PIXEL);
        led_pixels[index] = CHSV(hue, 255, level);
    }
}

static void led_render_comet(void)
{
    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 60);
    led_pixels[led_spin_pixel(0)] = CHSV(led_hue(), 255, 255);
}

static void led_render_dual_comet(void)
{
    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 60);
    led_pixels[led_spin_pixel(0)] = CHSV(led_hue(), 255, 255);
    led_pixels[led_spin_pixel(128)] = CHSV((uint8_t)(led_hue() + 128), 255, 255);
}

static void led_render_triple_comet(void)
{
    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 60);
    led_pixels[led_spin_pixel(0)] = CRGB::Red;
    led_pixels[led_spin_pixel(85)] = CRGB::Green;
    led_pixels[led_spin_pixel(170)] = CRGB::Blue;
}

static void led_render_chase(void)
{
    led_draw_chase(false);
}

static void led_render_rainbow_chase(void)
{
    led_draw_chase(true);
}

/* Repaints the ring one pixel at a time with a new colour per turn */
static void led_render_color_wipe(void)
{
    static uint8_t wipe_hue = 0;
    uint8_t position;

    position = (uint8_t)((led_frame_count / 2) % LED_PIXEL_COUNT);

    if (position == 0 && (led_frame_count & 1) == 0)
    {
        wipe_hue += 48;
    }

    led_pixels[position] = CHSV(wipe_hue, 255, 255);
}

static void led_render_fill_drain(void)
{
    uint8_t index;
    uint8_t position;
    uint8_t lit_count;

    position = (uint8_t)((led_frame_count / 2) % (2 * LED_PIXEL_COUNT));
    lit_count = position;

    if (position > LED_PIXEL_COUNT)
    {
        lit_count = (uint8_t)(2 * LED_PIXEL_COUNT - position);
    }

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        if (index < lit_count)
        {
            led_pixels[index] = CHSV(led_hue(), 255, 255);
        }
        else
        {
            led_pixels[index] = CRGB::Black;
        }
    }
}

/* Full ring with a dark gap going around */
static void led_render_loading_ring(void)
{
    uint8_t index;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        if (led_spin_distance(index) < LED_LOADING_GAP_PIXELS)
        {
            led_pixels[index] = CRGB::Black;
        }
        else
        {
            led_pixels[index] = CHSV(led_hue(), 255, 255);
        }
    }
}

static void led_render_sparkle(void)
{
    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 40);

    if (random8() < 80)
    {
        led_pixels[random8(LED_PIXEL_COUNT)] = CRGB::White;
    }
}

static void led_render_stars(void)
{
    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 6);

    if (random8() < 25)
    {
        led_pixels[random8(LED_PIXEL_COUNT)] = CRGB(255, 240, 200);
    }
}

static void led_render_confetti(void)
{
    uint8_t hue;

    hue = (uint8_t)(led_hue() + random8(64));

    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 10);
    led_pixels[random8(LED_PIXEL_COUNT)] += CHSV(hue, 200, 255);
}

/* One dot sweeping back and forth with a trail */
static void led_render_bounce(void)
{
    uint8_t angle;

    angle = (uint8_t)(led_frame_count * 3);

    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 30);
    led_pixels[led_wave_pixel(angle)] += CHSV(led_hue(), 255, 192);
}

/* Four dots sweeping at different speeds */
static void led_render_juggle(void)
{
    uint8_t dot;
    uint8_t angle;

    fadeToBlackBy(led_pixels, LED_PIXEL_COUNT, 30);

    for (dot = 0; dot < 4; dot++)
    {
        angle = (uint8_t)(led_frame_count * (dot + 2) + dot * 40);
        led_pixels[led_wave_pixel(angle)] += CHSV((uint8_t)(dot * 64), 220, 255);
    }
}

static void led_render_pulse(void)
{
    led_draw_palette(PartyColors_p, led_hue(), led_breath_level(6));
}

static void led_render_fire(void)
{
    led_draw_noise_palette(HeatColors_p, 70, 25);
}

static void led_render_candle(void)
{
    uint8_t level;

    level = qadd8(120, scale8(inoise8((uint16_t)(led_frame_count * 30)), 135));
    fill_solid(led_pixels, LED_PIXEL_COUNT, CHSV(25, 230, level));
}

static void led_render_ocean(void)
{
    led_draw_palette(OceanColors_p, (uint8_t)led_frame_count, 255);
}

static void led_render_lava(void)
{
    led_draw_palette(LavaColors_p, (uint8_t)led_frame_count, 255);
}

static void led_render_forest(void)
{
    led_draw_palette(ForestColors_p, (uint8_t)led_frame_count, 255);
}

static void led_render_party(void)
{
    led_draw_palette(PartyColors_p, (uint8_t)led_frame_count, 255);
}

static void led_render_cloud(void)
{
    led_draw_palette(CloudColors_p, (uint8_t)led_frame_count, 255);
}

static void led_render_rainbow_stripes(void)
{
    led_draw_palette(RainbowStripeColors_p, (uint8_t)led_frame_count, 255);
}

static void led_render_plasma(void)
{
    uint8_t index;
    uint8_t noise;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        noise = inoise8((uint16_t)(index * 40), (uint16_t)(led_frame_count * 8));
        led_pixels[index] = CHSV((uint8_t)(led_hue() + noise), 255, 255);
    }
}

static void led_render_ocean_noise(void)
{
    led_draw_noise_palette(OceanColors_p, 50, 6);
}

static void led_render_lava_noise(void)
{
    led_draw_noise_palette(LavaColors_p, 50, 6);
}

/* Red and blue halves swapping sides */
static void led_render_police(void)
{
    uint8_t index;
    bool is_swapped;
    bool is_first_half;

    is_swapped = ((led_frame_count / 10) & 1) != 0;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        is_first_half = (index < LED_PIXEL_COUNT / 2);

        if (is_first_half != is_swapped)
        {
            led_pixels[index] = CRGB::Red;
        }
        else
        {
            led_pixels[index] = CRGB::Blue;
        }
    }
}

/* Two opposite colours, each on half of the ring, going around */
static void led_render_spinning_halves(void)
{
    uint8_t index;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        if (led_spin_distance(index) < LED_PIXEL_COUNT / 2)
        {
            led_pixels[index] = CHSV(led_hue(), 255, 255);
        }
        else
        {
            led_pixels[index] = CHSV((uint8_t)(led_hue() + 128), 255, 255);
        }
    }
}

/* Red, green and blue thirds going around */
static void led_render_spinning_thirds(void)
{
    uint8_t index;
    uint8_t sector;

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        sector = (uint8_t)((led_spin_distance(index) * 3) / LED_PIXEL_COUNT);

        if (sector == 0)
        {
            led_pixels[index] = CRGB::Red;
        }
        else if (sector == 1)
        {
            led_pixels[index] = CRGB::Green;
        }
        else
        {
            led_pixels[index] = CRGB::Blue;
        }
    }
}

/* Odd and even pixels trade two opposite colours */
static void led_render_alternating(void)
{
    uint8_t index;
    uint8_t phase;

    phase = (uint8_t)((led_frame_count / 15) & 1);

    for (index = 0; index < LED_PIXEL_COUNT; index++)
    {
        if ((index & 1) == phase)
        {
            led_pixels[index] = CHSV(led_hue(), 255, 255);
        }
        else
        {
            led_pixels[index] = CHSV((uint8_t)(led_hue() + 128), 255, 255);
        }
    }
}

/* Two red beats, then a pause */
static void led_render_heartbeat(void)
{
    static const uint8_t beat_levels[14] =
    {
        90, 200, 255, 200, 90, 20, 20, 20, 60, 140, 180, 140, 60, 20
    };
    uint8_t step;
    uint8_t level;

    step = (uint8_t)(led_frame_count % 40);
    level = 20;

    if (step < sizeof(beat_levels))
    {
        level = beat_levels[step];
    }

    fill_solid(led_pixels, LED_PIXEL_COUNT, CRGB(level, 0, 0));
}

/* Blue at 0 % duty, red at 100 % */
static void led_render_speed_color(void)
{
    uint8_t hue;

    hue = (uint8_t)(160 - ((uint16_t)fan_duty_percent * 160) / 100);
    fill_solid(led_pixels, LED_PIXEL_COUNT, CHSV(hue, 255, 255));
}

/****************************************************************************
 * LED mode tables
 ****************************************************************************/

/* Mode numbers follow this order, solid colours come after it */
static const led_render_function led_animated_renderers[] =
{
    led_render_rainbow,
    led_render_pastel_rainbow,
    led_render_color_cycle,
    led_render_breathing,
    led_render_rainbow_breathing,
    led_render_comet,
    led_render_dual_comet,
    led_render_triple_comet,
    led_render_chase,
    led_render_rainbow_chase,
    led_render_color_wipe,
    led_render_fill_drain,
    led_render_loading_ring,
    led_render_sparkle,
    led_render_stars,
    led_render_confetti,
    led_render_bounce,
    led_render_juggle,
    led_render_pulse,
    led_render_fire,
    led_render_candle,
    led_render_ocean,
    led_render_lava,
    led_render_forest,
    led_render_party,
    led_render_cloud,
    led_render_rainbow_stripes,
    led_render_plasma,
    led_render_ocean_noise,
    led_render_lava_noise,
    led_render_police,
    led_render_spinning_halves,
    led_render_spinning_thirds,
    led_render_alternating,
    led_render_heartbeat,
    led_render_speed_color
};

/* Red, orange, yellow, green, cyan, blue, purple, pink, warm white,
 * white, off */
static const uint32_t led_solid_color_codes[] =
{
    0xFF0000,
    0xFF6000,
    0xFFD000,
    0x00FF00,
    0x00FFFF,
    0x0000FF,
    0x8000FF,
    0xFF0080,
    0xFFB060,
    0xFFFFFF,
    0x000000
};

#define LED_ANIMATED_MODE_COUNT \
    (sizeof(led_animated_renderers) / sizeof(led_animated_renderers[0]))
#define LED_SOLID_COLOR_COUNT \
    (sizeof(led_solid_color_codes) / sizeof(led_solid_color_codes[0]))
#define LED_MODE_COUNT \
    (LED_ANIMATED_MODE_COUNT + LED_SOLID_COLOR_COUNT)

/****************************************************************************
 * Settings
 ****************************************************************************/

/* Writes only the bytes that changed */
static void settings_save(void)
{
    EEPROM.update(SETTINGS_ADDRESS_MAGIC, SETTINGS_MAGIC);
    EEPROM.update(SETTINGS_ADDRESS_DUTY, fan_duty_percent);
    EEPROM.update(SETTINGS_ADDRESS_LED_MODE, led_mode);
    EEPROM.update(SETTINGS_ADDRESS_LED_BRIGHTNESS, led_brightness_index);
}

/* Restores the stored settings, or the defaults when nothing valid is stored */
static void settings_load(void)
{
    uint8_t duty_percent;
    uint8_t mode;
    uint8_t brightness_index;

    duty_percent = FAN_DEFAULT_DUTY_PERCENT;
    mode = LED_DEFAULT_MODE;
    brightness_index = LED_DEFAULT_BRIGHTNESS_INDEX;

    if (EEPROM.read(SETTINGS_ADDRESS_MAGIC) == SETTINGS_MAGIC)
    {
        duty_percent = EEPROM.read(SETTINGS_ADDRESS_DUTY);
        mode = EEPROM.read(SETTINGS_ADDRESS_LED_MODE);
        brightness_index = EEPROM.read(SETTINGS_ADDRESS_LED_BRIGHTNESS);
    }

    if (brightness_index >= LED_BRIGHTNESS_LEVEL_COUNT)
    {
        brightness_index = LED_DEFAULT_BRIGHTNESS_INDEX;
    }

    if (duty_percent > 100)
    {
        duty_percent = FAN_DEFAULT_DUTY_PERCENT;
    }

    if (mode >= LED_MODE_COUNT)
    {
        mode = LED_DEFAULT_MODE;
    }

    led_mode = mode;
    led_brightness_index = brightness_index;
    fan_set_duty(duty_percent);
}

/****************************************************************************
 * Fan control
 ****************************************************************************/

/* Adds one step, and wraps to 0 % when already at 100 % */
static void fan_step_duty(void)
{
    uint8_t percent;

    if (fan_duty_percent >= 100)
    {
        percent = 0;
    }
    else
    {
        percent = fan_duty_percent + FAN_DUTY_STEP_PERCENT;
    }

    fan_set_duty(percent);
    settings_save();
}

/* Reads decimal digits until a line ending, then applies the duty */
static void fan_serial_poll(void)
{
    static uint16_t value = 0;
    static bool has_digits = false;
    char c;

    while (Serial.available() > 0)
    {
        c = (char)Serial.read();

        if (c >= '0' && c <= '9')
        {
            value = (uint16_t)(value * 10 + (c - '0'));
            has_digits = true;

            if (value > 100)
            {
                value = 100;
            }
        }
        else if (c == '\n' || c == '\r')
        {
            if (has_digits)
            {
                fan_set_duty((uint8_t)value);
                settings_save();
            }

            value = 0;
            has_digits = false;
        }
    }
}

/* Prints duty, measured speed and LED mode once per report period */
static void fan_report_poll(void)
{
    uint32_t now_ms;
    uint32_t elapsed_ms;
    uint32_t rpm;
    uint16_t pulses;

    now_ms = millis();
    elapsed_ms = now_ms - fan_report_last_ms;

    if (elapsed_ms < FAN_REPORT_PERIOD_MS)
    {
        return;
    }

    noInterrupts();
    pulses = fan_tach_pulse_count;
    fan_tach_pulse_count = 0;
    interrupts();

    fan_report_last_ms = now_ms;
    rpm = ((uint32_t)pulses * 60000UL) / (elapsed_ms * FAN_TACH_PULSES_PER_REV);

    Serial.print("duty=");
    Serial.print(fan_duty_percent);
    Serial.print("% rpm=");
    Serial.print(rpm);
    Serial.print(" led_mode=");
    Serial.println(led_mode);
}

/****************************************************************************
 * LED control
 ****************************************************************************/

/* Scales the pixel brightness and the current cap by the active level */
static void led_apply_brightness(void)
{
    uint8_t level;
    uint32_t power_mw;

    level = led_brightness_levels[led_brightness_index];
    power_mw = ((uint32_t)LED_SUPPLY_MILLIVOLTS * LED_CURRENT_LIMIT_MA) / 1000;
    power_mw = (power_mw * level) / 255;

    FastLED.setBrightness(level);
    FastLED.setMaxPowerInMilliWatts(power_mw);
    led_redraw_pending = true;
}

/* Steps one level up, and wraps from the brightest to the dimmest */
static void led_next_brightness(void)
{
    led_brightness_index++;

    if (led_brightness_index >= LED_BRIGHTNESS_LEVEL_COUNT)
    {
        led_brightness_index = 0;
    }

    led_apply_brightness();
    settings_save();
}

static void led_init(void)
{
    FastLED.addLeds<WS2812B, LED_DATA_PIN, GRB>(led_pixels, LED_PIXEL_COUNT);
    led_apply_brightness();
    FastLED.clear(true);
}

/* Switches mode and clears trails left by the old one */
static void led_set_mode(uint8_t mode)
{
    led_mode = mode;

    fill_solid(led_pixels, LED_PIXEL_COUNT, CRGB::Black);
    led_redraw_pending = true;
    settings_save();
}

static void led_next_mode(void)
{
    uint8_t mode;

    mode = led_mode + 1;

    if (mode >= LED_MODE_COUNT)
    {
        mode = 0;
    }

    led_set_mode(mode);
}

/* Draws one frame of the active mode */
static void led_render(void)
{
    uint8_t solid_index;

    if (led_mode < LED_ANIMATED_MODE_COUNT)
    {
        led_animated_renderers[led_mode]();
    }
    else
    {
        solid_index = (uint8_t)(led_mode - LED_ANIMATED_MODE_COUNT);
        fill_solid(led_pixels, LED_PIXEL_COUNT, CRGB(led_solid_color_codes[solid_index]));
    }

    FastLED.show();
}

/* Animated modes redraw every period, solid colours only after a change */
static void led_poll(void)
{
    uint32_t now_ms;
    bool is_animated;

    now_ms = millis();

    if (now_ms - led_update_last_ms < LED_UPDATE_PERIOD_MS)
    {
        return;
    }

    led_update_last_ms = now_ms;
    is_animated = (led_mode < LED_ANIMATED_MODE_COUNT);

    if (!is_animated && !led_redraw_pending)
    {
        return;
    }

    led_frame_count++;
    led_hue_phase += LED_HUE_PHASE_STEP;
    led_spin_phase += LED_SPIN_PHASE_STEP;

    led_render();
    led_redraw_pending = false;
}

/****************************************************************************
 * Buttons
 ****************************************************************************/

static void button_init(void)
{
    uint8_t index;

    for (index = 0; index < BUTTON_COUNT; index++)
    {
        pinMode(button_pins[index], INPUT_PULLUP);
        button_raw_pressed[index] = false;
        button_stable_pressed[index] = false;
        button_raw_change_ms[index] = 0;
        button_press_start_ms[index] = 0;
        button_long_hold_reported[index] = false;
    }
}

/* Debounces one button and returns a BUTTON_EVENT code.
 * A hold reports LONG_HOLD once, and then no SHORT_RELEASE. */
static uint8_t button_poll_event(uint8_t index)
{
    uint32_t now_ms;
    bool raw_pressed;

    now_ms = millis();
    raw_pressed = (digitalRead(button_pins[index]) == LOW);

    if (raw_pressed != button_raw_pressed[index])
    {
        button_raw_pressed[index] = raw_pressed;
        button_raw_change_ms[index] = now_ms;
        return BUTTON_EVENT_NONE;
    }

    if (raw_pressed != button_stable_pressed[index])
    {
        if (now_ms - button_raw_change_ms[index] < BUTTON_DEBOUNCE_MS)
        {
            return BUTTON_EVENT_NONE;
        }

        button_stable_pressed[index] = raw_pressed;

        if (raw_pressed)
        {
            button_press_start_ms[index] = now_ms;
            button_long_hold_reported[index] = false;
            return BUTTON_EVENT_PRESS;
        }

        if (button_long_hold_reported[index])
        {
            return BUTTON_EVENT_NONE;
        }

        return BUTTON_EVENT_SHORT_RELEASE;
    }

    if (raw_pressed && !button_long_hold_reported[index] &&
        now_ms - button_press_start_ms[index] >= BUTTON_LONG_PRESS_MS)
    {
        button_long_hold_reported[index] = true;
        return BUTTON_EVENT_LONG_HOLD;
    }

    return BUTTON_EVENT_NONE;
}

static void button_poll(void)
{
    uint8_t event;

    event = button_poll_event(BUTTON_INDEX_LED_MODE);

    if (event == BUTTON_EVENT_SHORT_RELEASE)
    {
        led_next_mode();
    }
    else if (event == BUTTON_EVENT_LONG_HOLD)
    {
        led_next_brightness();
    }

    event = button_poll_event(BUTTON_INDEX_FAN_SPEED);

    if (event == BUTTON_EVENT_PRESS)
    {
        fan_step_duty();
    }
}

/****************************************************************************
 * Arduino entry points
 ****************************************************************************/

void setup(void)
{
    Serial.begin(SERIAL_BAUD_RATE);

    fan_pwm_init();
    settings_load();

    /* Tach output is open collector, so it needs the pull-up */
    pinMode(FAN_TACH_PIN, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(FAN_TACH_PIN), fan_tach_isr, FALLING);

    led_init();
    button_init();

    fan_report_last_ms = millis();
    led_update_last_ms = fan_report_last_ms;
}

void loop(void)
{
    button_poll();
    fan_serial_poll();
    fan_report_poll();
    led_poll();
}
