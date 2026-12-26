# Windows x64

Extract the whole ZIP to a writable folder. Keep the DLLs beside
kcbs2-drm-player.exe. Launch the executable with a desktop OpenGL 3.3 driver.

## Quick checks

In PowerShell, from the extracted folder, run

    .\kcbs2-drm-player.exe --version
    .\kcbs2-drm-player.exe --check-package

The second command requires the file, RTL-SDR, Airspy HF+ and HackRF libraries.
Zero USB devices is fine. UHD is optional and installed separately for USRP.
Use --list-backends to inspect individual results. A loaded library does not
verify the device driver, antenna or audio output.

## Playback

- Drop a two-channel IQ WAV onto the window, or select IQ File and Browse.
  For raw samples choose the correct sample rate before starting.
- Select LPF → Auto for automatic narrow or wide DRM filtering. An existing
  config.ini keeps its saved manual filter until you change it.
- Select Out to switch audio devices. Refresh audio reopens the output.
- Enable Retry before starting a network source for automatic reconnection.
  WSS checks the server identity. A certificate error requires a valid trust
  chain and the correct server name.

Settings live under %APPDATA%\kcbs2-drm-player. Include the program version,
backend output and exact error message in bug reports. Omit private URLs.
