# ESP32-S3 USB Webcam Streamer

Streams a USB UVC webcam connected to an ESP32-S3 (USB OTG Host) over HTTP MJPEG (`http://<esp-ip>/stream`) for Frigate.

## Hardware Requirements
- ESP32-S3 with USB OTG (GPIO19/20)
- USB-C OTG adapter + external 5V power supply for the USB webcam

## Build & Flash
Built with `espressif/idf:v5.3` targeting `esp32s3` (16MB flash, 8MB PSRAM).
