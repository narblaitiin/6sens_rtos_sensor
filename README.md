# Code for 6Sens Project

## Overview

This application allow the monitoring of geological events, via a vibration sensor.

It features :
- Vibration acquisition and analysis with the STA/LTA algorithm
- LoRa communication to send the anomaly detected, samples linked to anomalies, and sensor status (temperature, battery, humidity)
- Zephyr filesystem support for storing acquired samples, and the sensor logs

The version of Zephyr RTOS used is the version v4.3.0.

## Board used
Original MDBT50Q board, powered by battery/solar panel. (see 6sens_prj repository/hardware part, for more information.)

## General Information of Application
You will need to register new devices in your application (with OTAA activation method). Once this is done, retain the TTN Device Address(4 Bytes), the TTN Network Key(16 Bytes) and the TTN Application Key (16 Bytes). You also have to make sure that the activation method is OTAA.

    - After you account was created, you have to create a new application
    - After that, you have to add a new end device on this application. You have to complete the various fields using the available data below in manually mode :
        Frequency Plan                  Europe 863-870 MHz (SF9 for RX2 - Recommended)
        LoRaWAN Version                 MAC V1.0.4
        Regional Parameter Version      RP002 Regional Parameters 1.0.4
        Activation by personalization   OTAA
        Application ID                  give a name
        JoinEUI                         00 00 00 00 00 00 00 00
        DevUI number 1                  random value for 8-byte address
        Device                          random value for 4-byte address
        AppKey                          random value for 16-byte address
        NwkSKey                         random value for 16-byte address
        AppSKey                         random value for 16-byte address

## Building and Running

To build the application, first follow [Zephy Quickstart](https://docs.zephyrproject.org/latest/develop/getting_started/index.html) to install all the dependencies.

Then, clone this repository in the `applications` folder of `zephyrproject`. 

The active board definition is in `zephyr/boards/raytac/mdbt50q_lora_dev_v3/`.
The `.dts` and `-pinctrl.dtsi` copies in the application root are not loaded by Zephyr.
The V3 application overlay is selected automatically from `boards/mdbt50q_lora_dev_v3.overlay`.

Finally, run in the `zephyrproject` folder the following commands :

**Command to use**
```bash
# First, export your NODE_ID. Test node ID is 666
export NODE_ID=X

# Clean the existing build
west build -t pristine

# Build the application
west build -p always -b mdbt50q_lora_dev_v3/nrf52840 applications/6sens_rtos_sensor

# Flash it
west flash --runner jlink
```

## Testing

Units tests for the sensors are available in the `tests` folder.

They are separated in two types :

- `hardware-tests`, which verify that the sensor hardware is working correctly
- `software-tests`, which verify if the sensor algorithms are correct (STA/LTA) 

Check the README at the root of `hardware-tests` or `software-tests` for more info.

## Analysing data

All the scripts are located in the `analysis_scripts` folder.

### 1. Download the Data

First, grab the raw files off your board using download_data.py. This script connects via J-Link RTT, decodes the base64 chunks, and reconstructs your board's filesystem locally.

Run the script and specify the output folder :

`python download_data.py -o experiment/node_1`

Then, push the "dump button" on the board (for now, named `button1`).

The folder node_1 should contain the following folders :
- _data_, which contains recorded anomalies, identified by their timestamp (`signal_<timestamp>.dat`)
- _logs_, which contains the sensor logs

### 2. Visualize the data

Use display_samples.py to inspect signal graphs and timeline events. The script supports three modes:

#### Mode `all`: Overview (All Signals on One Page)

This script generates an A4 pdf containing all the recorded signals. 
It should be given the folder which contains the signals (signal_XXXX.dat) as input.
The pdf is generated in a folder named `out`, but this can be specified with the `-o` option.

`python display_samples.py all experiment/node_1/data`

#### Mode `single`: Signals alone

Generates a separate figure for every individual .dat file.

`python display_samples.py single experiment/node_1/data -o out/`

#### Mode 'timeline`: Timeline View

Shows detected events across multiple sensor nodes on a shared timeline.

`python display_samples.py timeline experiment/ -o out/`

Note for Timeline Mode: Point folder to the top-level parent folder (e.g., experiment/) containing your node_1, node_2, etc. folders.

### 3. Analyze Co-Detections

Run get_codetect.py to aggregate anomalies that occur close in time across multiple nodes.
The script scans directories matching node* and groups anomalies across nodes if they occur less than 5 seconds apart.

Run the script in the `experiment` folder :

`python get_codetect.py`

## V3 memory and battery update (2026-12-02)

This application uses direct boot through SWD/J-Link, **without MCUboot**.
The linker is bounded by the `application` partition with
`CONFIG_USE_DT_CODE_PARTITION=y`. Do not enable MCUboot without providing
an appropriate bootloader/image partition layout.

| Memory | Partition | Offset | Size | Mount |
| --- | --- | --- | --- | --- |
| Internal nRF52840 | application | 0x000000 | 0x100000 (1 MiB) | firmware |
| External MX25R6435F | data_storage | 0x000000 | 0x7C0000 (7.75 MiB) | /data |
| External MX25R6435F | log_storage | 0x7C0000 | 0x040000 (256 KiB) | /log |

Offsets are relative to their own flash device. Compile-time checks require
both filesystems to use QSPI and prevent overlaps or overflow.
Old files in **internal** flash are not migrated automatically. Export any
needed records before flashing this version: the new firmware can occupy
those old internal storage addresses. On the first boot, the existing
LittleFS auto-format behavior initializes unformatted **external** partitions.
No hardware has been flashed as part of this source update.

The V3 board supplies ADC channel 0 (P0.02, geophone, 10 us) and channel 1
(P0.03, battery, 40 us). The overlay no longer overrides those timings.
`app_adc_get_bat()` enables EN_BAT/P0.31, waits 5 ms, discards the first reading,
reads the battery, and disables the divider even on ADC errors. It uses the
1 Mohm + 1 Mohm ratio from Devicetree (VBAT = 2 * ADC voltage) and returns
negative errno on failure. ADC transactions use a mutex and caller-owned
buffers so battery measurements cannot overwrite geophone samples.
The generic voltage-divider sensor driver is disabled to keep a single
owner for EN_BAT and the SAADC configuration.
The delay and battery accuracy require verification against a meter on the
prototype because the divider is high impedance.

The sampling period (10 ms / nominal 100 samples/s), STA/LTA settings, radio
policy and TTN credentials are unchanged. This update does not validate
anti-aliasing or a 100 Hz signal bandwidth; that requires a separate sampling
and filtering review. For consumption measurements, the default application
still joins LoRaWAN and periodically transmits; it is not a radio-sleep test.

Build from the Zephyr workspace, retaining your actual node ID:

```sh
export NODE_ID=<your-node-id>
west build -p always -b mdbt50q_lora_dev_v3/nrf52840 applications/6sens_rtos_sensor
```

Hardware ADC tests now also check EN_BAT deassertion and concurrent
battery/geophone reads. Compile them separately with:

```sh
west build -p always -b mdbt50q_lora_dev_v3/nrf52840 -d build-hardware-tests applications/6sens_rtos_sensor/tests/hardware-tests
```

The hardware tests require a connected battery and a quiet, powered analog
input. They also include RTC/LoRa tests; run them deliberately on a test board.
