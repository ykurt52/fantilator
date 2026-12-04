# fantilator sketch

Speed control and ARGB lighting for a 4-pin PWM fan on an Arduino Uno.

Source: `arduino/fantilator/fantilator.ino`

## What it does

- Drives the fan PWM input from D9 at 25 kHz (Timer1).
- Fan speed button adds 10 % duty per press, and wraps from 100 % to 0 %.
- LED mode button: short press steps through 47 LED modes, long press
  steps through 5 brightness levels.
- Counts tach pulses on D2 and prints the fan speed once per second.
- Keeps the last duty, LED mode and brightness in EEPROM and restores
  them at power up. A board with no stored settings starts at 30 % duty,
  mode 0 and full brightness.
- Caps the LED current at 150 mA at full brightness.

## Requirements

- FastLED library (Arduino IDE: Tools > Manage Libraries > "FastLED").

## Wiring

| Signal           | Connect to               |
|------------------|--------------------------|
| Fan pin 1 GND    | Supply GND and Uno GND   |
| Fan pin 2 +12 V  | 12 V supply              |
| Fan pin 3 tach   | Uno D2                   |
| Fan pin 4 PWM    | Uno D9                   |
| ARGB +5 V        | Uno 5V                   |
| ARGB data        | Uno D6                   |
| ARGB GND         | Uno GND                  |
| LED mode button  | Between Uno D4 and GND   |
| Fan speed button | Between Uno D5 and GND   |

The supply GND and the Uno GND must be common. The buttons use the
internal pull-ups, so no external resistors are needed.

## How to run

1. Open `arduino/fantilator/fantilator.ino` in the Arduino IDE.
2. Select board "Arduino Uno" and the COM port, then upload.
3. Optional: open the serial monitor at 9600 baud, line ending "Newline".

## Input

| Input                       | Effect                                         |
|-----------------------------|------------------------------------------------|
| Fan speed button            | Duty +10 %, then 100 % -> 0 %                  |
| LED mode button, short      | Next LED mode on release, wraps after the last |
| LED mode button, held 0.6 s | Next brightness level, wraps to the dimmest    |
| Serial `0`-`100`            | Sets the duty directly, values above 100 clamp |

## LED modes

| Mode | Name              | What it shows                               |
|------|-------------------|---------------------------------------------|
| 0    | Rainbow           | Rainbow rotating around the ring            |
| 1    | Pastel rainbow    | Same, with soft colours                     |
| 2    | Colour cycle      | Whole ring slowly changing colour           |
| 3    | Breathing         | Whole ring pulsing, colour drifts           |
| 4    | Rainbow breathing | Rainbow pulsing                             |
| 5    | Comet             | One dot with a tail going around            |
| 6    | Dual comet        | Two opposite comets                         |
| 7    | Triple comet      | Red, green and blue comets                  |
| 8    | Chase             | Every third pixel lit, stepping             |
| 9    | Rainbow chase     | Same, rainbow coloured                      |
| 10   | Colour wipe       | Ring repainted pixel by pixel               |
| 11   | Fill and drain    | Ring fills up, then empties                 |
| 12   | Loading ring      | Full ring with a dark gap going around      |
| 13   | Sparkle           | White flashes                               |
| 14   | Stars             | Slow warm white twinkles                    |
| 15   | Confetti          | Random coloured speckles                    |
| 16   | Bounce            | One dot sweeping back and forth             |
| 17   | Juggle            | Four dots sweeping at different speeds      |
| 18   | Pulse             | Party colours pulsing                       |
| 19   | Fire              | Flickering flame colours                    |
| 20   | Candle            | Warm orange flicker                         |
| 21   | Ocean             | Blue and aqua drifting                      |
| 22   | Lava              | Red and orange drifting                     |
| 23   | Forest            | Green tones drifting                        |
| 24   | Party             | Purple, orange and blue drifting            |
| 25   | Cloud             | Soft blue and white drifting                |
| 26   | Rainbow stripes   | Rainbow with dark stripes drifting          |
| 27   | Plasma            | Organic colour blobs                        |
| 28   | Ocean noise       | Organic blue and aqua                       |
| 29   | Lava noise        | Organic red and orange                      |
| 30   | Police            | Red and blue halves swapping                |
| 31   | Spinning halves   | Two opposite colours going around           |
| 32   | Spinning thirds   | Red, green and blue thirds going around     |
| 33   | Alternating       | Odd and even pixels trading two colours     |
| 34   | Heartbeat         | Two red beats, then a pause                 |
| 35   | Speed colour      | Blue at 0 % duty, red at 100 %              |
| 36   | Red               | Solid                                       |
| 37   | Orange            | Solid                                       |
| 38   | Yellow            | Solid                                       |
| 39   | Green             | Solid                                       |
| 40   | Cyan              | Solid                                       |
| 41   | Blue              | Solid                                       |
| 42   | Purple            | Solid                                       |
| 43   | Pink              | Solid                                       |
| 44   | Warm white        | Solid                                       |
| 45   | White             | Solid                                       |
| 46   | Off               | LEDs dark                                   |

Brightness levels are about 10, 25, 45, 70 and 100 %. Each level scales
both the pixel brightness and the current cap.

To add a mode, write a `led_render_...` function and append it to
`led_animated_renderers`. To add a solid colour, append its code to
`led_solid_color_codes`. Change `SETTINGS_MAGIC` when the order changes.

## Output

One line per second:

```
duty=<percent>% rpm=<speed> led_mode=<mode>
```

## Example

```
> 50
duty=50% rpm=840 led_mode=0
duty=50% rpm=838 led_mode=0
```

The rpm numbers above are illustrative, not measured.

## Settings

Defines at the top of the sketch:

| Define                  | Meaning                                    |
|-------------------------|--------------------------------------------|
| `FAN_DUTY_STEP_PERCENT` | Duty added per fan speed button press      |
| `BUTTON_LONG_PRESS_MS`  | Hold time that counts as a long press      |
| `LED_PIXEL_COUNT`       | Number of LEDs in the fan, must be exact   |
| `LED_CURRENT_LIMIT_MA`  | LED current cap at full brightness         |
| `LED_UPDATE_PERIOD_MS`  | Animation frame period                     |
| `SERIAL_BAUD_RATE`      | Kept at 9600 so LED frames drop no bytes   |
| `SETTINGS_MAGIC`        | Marks a valid EEPROM settings block        |

If `LED_PIXEL_COUNT` is larger than the real LED count, the moving modes
(comet, loading ring) disappear for part of each turn. Lower it until the
dot goes around without a pause.

## Stored settings

EEPROM bytes 0 to 3 hold a magic byte, the duty, the LED mode and the
brightness level. They are written on each button press or serial duty
command, and only the bytes that changed are rewritten.
