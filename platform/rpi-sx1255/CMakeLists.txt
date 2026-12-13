# Raspberry Pi 3, 4 or Zero 2 W with the SX1255 HAT of the M17 Project
# (SX1255 transceiver, I/Q over I2S, no PA). See README.md.
#   ctl/        fart-rpi-ctl, the RF path helper
#   tests/      the helper against the stand-in of libsx1255 of the LinHT
# The radio backend is alsa of the core (src/radio/alsa.c).
add_subdirectory(ctl)
add_subdirectory(tests)
