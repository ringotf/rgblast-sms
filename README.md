# RGBlast - RGB + Audio To HDMI For Sega Master System & Genesis/Mega Drive

- Sega Master System : (See "sms" branch) - Work in progress! 
- Sega Genesis/Mega Drive : (See "md" branch)  - Work in progress! 

## Description

The original RGBlast project was a 2-bit flash analog-to-digital converter RP2040-based video capture for the Sega Mega-Drive/Genesis... which is ideal for capturing the RGB222 video signals from the Sega Master System!

This SMS variant has been updated to multiplex the RGB channels and reduce the number of comparators required from 9 to only 3.
Designed to replace the original RF Module.
Micro-HDMI so no case mods required, but room for full-size HDMI if preferred.

## Features

- RGB222 Capture to 24-Bit RGB888
- Onscreen Menu Options (See below)
- Mono Audio Capture
- DVI/HDMI output using [ikjordan PicoDVI fork](https://github.com/ikjordan/picodvi)

## Onscreen Menu Options

Onscreen Menu is activated by pressing "Pause + 1 + 2". 
Options are saved to "config.txt" on USB drive, and a custom boot logo can be used with a "logo.png" image up to 96x32.

- Scanlines
    - Off - No scanlines (Default).
    - Solid - Vary from black to white.
    - Dim - % Scale each RGB channel of the pixel on the line above towards black.
    - Luma - % Scale by brightness of the pixel on the line above (Essentially same as 'Dim').
    - Intensity - Variable adjustment of the current scanline effect.
- Fine Tuning
    - ADC Step +/- 100mv - Step size between RGB levels.
    - Black Lift +/- 100mv - Adjusts initial offset above black level before first step.
    - Sync Level 0-100% - Level for csync comparison from black level 0% to sync tip 100%.
    - Sync Delay 0-31 - Number of delay cycles after sync before first pixel capture.
- Boot Logo - Off-30s - How long boot logo is shown in top-left corner, customisable (see above).
- Reset To Default - Reset all options to default values.

## Demo Video

[<img src="images/video_thumb.jpg" width="400">](https://youtube.com/shorts/fzoDApS1l0w)

## Schematics
Schematics can be found in [circuit-schematics/rgblast-sms.pdf](circuit-schematics/rgblast-sms.pdf)

[<img src="images/rgblast-sms-schematics.png" width="800">](circuit-schematics/rgblast-sms.pdf)

## Installation

RF Module replacment installation steps for Sega Master System:

1. Remove SMS motherboard from case.
1. Desolder RF Module from SMS motherboard.
1. Place header pins in holes left by RF module.
1. Place RGBlast-SMS PCB on header pins, solder to the top of the PCB, but *do not solder underneath* the SMS motherboard yet!
1. Remove RGBlast-SMS PCB, place header pins for the Pro-Micro RP2040 pico.
1. Place the Pro-Micro RP2040 on header pins and solder in place on both sides.
1. Insert HDMI cable to the connector, insert usb cable to the Pro-Micro Pico, ensure the testcard image shows on screen.
1. Place the Assembled PCB on the SMS motherboard.
1. Turn the SMS motherboard upside and solder the header pins in place.
1. Solder wires for the required connections:
    1. R/G/B/SYnc to the outputs from CXA1145.
    1. For PAL60 mode, lift pin 57 on the 315-5246 VDP from the motherboard, and solder the pin on the IC to PAL pad on RGBlast-SMS PCB.
    1. Pause (PS) to pull-up resistor near pause button.
    1. D0/1/2/3 TL/TR/TH to relevant pins on 315-5216/315-5237 I/O Controller for Controller 1 Up/Down/Left/Right/TL/TR/TH.
1. Install the SMS motherboard in the case.
1. Connect the SMS power and HDMI, turn on and ensure the video output works.
1. Check On-Screen Menu shows when holding Pause + Button 1 + Button 2 together.
1. Use On-Screen Menu to fine-tune any picture problems. [sverx's 240p test suite](https://github.com/sverx/SMSTestSuite) has useful video tests to calibrate settings. Sync Delay is most likely to need tweaking up/down depending on length of wires on the RGB/Sync connections.


----
----

Original Readme:

# SEGA Genesis RGBlast Processor - RP2040 code & Schematics

A hardware design for capturing RGB direct from a SEGA Genesis and delivering it via USB to a PC.

## Description

The SEGA Genesis RGBlast Processor is a Raspi Pico based video capture device that directly digitizes the RGB output of a SEGA Genesis and delivers it via USB to a host computer.

The analog channels (RGB) are captured via a 2 bit Flash ADC which is half hardware and half PIO program.

To build a functioning version from scratch, please see the circuit-schematics folder. PCB Schematics will be released if/when a proven design is achieved. Here is one of the latest prototypes as built from the schematic:

![image](https://user-images.githubusercontent.com/127321359/224458808-1a91d507-6a59-4f87-ad3d-20f5ef828fd9.png)


At the moment this device is capable of 6 bits per pixel, ~30FPS. Video is fairly noisy in the test PCBs which have been constructed:


https://user-images.githubusercontent.com/127321359/224463316-a748747a-c26d-4245-b84a-755739763bbe.mp4

## Getting Started

Building this to a Raspi Pico requires the C/C++ SDK: https://www.raspberrypi.com/documentation/microcontrollers/c_sdk.html

It is possible to test this device with more commonly available parts. For example utilizing LM393s as comparators (rather than the MCP6569) on a breadboard will work, but the image will be very noisy/sloppy.

You could also utilize the Raspi Pico's built-in USB (instead of the FTDI external device.) Framerates will be significantly lower.

Please see the Rust client project for the software which can receive and decode the incoming 6bpp stream to a simple application window.

## Authors

Contributors names and contact info

JP Stringham
[@jotapeh](https://mastodon.gamedev.place/@jotapeh)

## Version History

* 0.1
    * Initial Release

## License

This project is licensed under the MIT License - see the LICENSE file for details
