# Original S2 Mini Flash Backup

- **File:** `s2mini_flash_4MB_original.bin`
- **Size:** `4,194,304` bytes (4 MB full flash dump from `0x000000` to `0x400000`)
- **SHA-256:** `3CA7C1FAE8A4DDE8CB4A08C68F9E80F7D1137AC151746A6A41C23C0C44E8404E`
- **Chip:** `ESP32-S2FNR2` (rev v0.0), MAC `84:f7:03:ea:dc:a0`
- **Original FQBN:** `esp32:esp32:esp32s2:UploadSpeed=921600,CDCOnBoot=cdc,MSCOnBoot=default,DFUOnBoot=default,UploadMode=cdc,CPUFreq=240,FlashFreq=80,FlashMode=qio,FlashSize=4M,PartitionScheme=default,DebugLevel=none,PSRAM=enabled,EraseFlash=none,JTAGAdapter=default,ZigbeeMode=default`

## Restore Command

1. Hold **`0` (BOOT)**, tap **`RST`**, release **`0`**.
2. Run:

```powershell
esptool.exe --chip esp32s2 --port COM3 --baud 921600 --before no-reset write-flash 0x0 s2mini_flash_4MB_original.bin
```
