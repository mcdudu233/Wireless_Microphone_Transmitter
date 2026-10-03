# Developer configuration regression

`run.py` compiles the production configuration code and the developer packet case extracted directly from `src/module/rf.cpp`. Hardware and Preferences are strict fakes; the test covers old battery calibration migration, V2.2 developer settings migration to V2.3, reboot persistence, unrelated NVS keys, derived USB version, wire length/version/boolean/range validation, unaligned packets, BLE/WiFi acknowledgements, failed NVS writes, and retries without redundant writes.

Example from the project root, with a host compiler environment already configured:

```text
python test/developer/run.py --compiler cl --output <scratch-directory>
```

The MSVC path translates only GCC packed-record syntax into pack pragmas. GCC is also supported. This test does not replace device checks for AGC sound, radio delivery, sleep, LED brightness, and FreeRTOS stack high-water marks.
