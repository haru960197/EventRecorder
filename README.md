## Get Started

### 1. Loading the sensor driver and formats

```bash
cd ~
sudo dtoverlay genx320,cam0
./rp5_setup_v4l.sh
```

### 2. Build

```bash
cd build
./build.sh
```

Or run CMake manually:

```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . --config Release
```

### 3. Run

```bash
# Start interactive continuous recording (default: 2.5 seconds per capture, output to current directory)
./build/event_recorder

# Record 5 seconds per capture
./build/event_recorder -t 5.0

# Save recordings into a specific directory
./build/event_recorder -d ./recordings

# Use a custom recording config file
./build/event_recorder -c ./config/custom_recording_config.json

# Show help
./build/event_recorder -h
```

The program keeps the camera open via Metavision HAL and records EVT3 `.raw` files sequentially in class rotation order according to `config/recording_config.json`:

- **Enter**: Record the next file in rotation (`disgust_000.raw` -> `happiness_000.raw` -> `others_000.raw` -> `repression_000.raw` -> `surprise_000.raw` -> `disgust_001.raw` -> ...). The next class and index are automatically determined from existing `.raw` files in the output directory.
- **`/` + Enter**: Delete the most recently recorded `.raw` file in the current session and return to the waiting state for that trial (can be entered using `/` and Enter on a standard keyboard or numpad).
- **`q` + Enter** or **`Ctrl+C`**: Clear the hot pixel mask (if applied), stop the camera stream, and exit safely.

#### Recording Configuration (`config/recording_config.json`)

The class list and filename format are configurable via `config/recording_config.json` (or via `-c` / `--config`):

```json
{
  "classes": [
    "disgust",
    "happiness",
    "others",
    "repression",
    "surprise"
  ],
  "index_digits": 3,
  "start_index": 0,
  "separator": "_",
  "total_trials": 75
}
```

- `classes`: Ordered list of class names to rotate through. Set to `[]` to fall back to sequential numeric naming (`000.raw`, `001.raw`, ...).
- `index_digits`: Zero-padding width for the sequence index (`1` to `10`, default: `3`).
- `start_index`: Starting sequence index (`>= 0`, default: `0`).
- `separator`: Delimiter between class name and index (default: `"_"`).
- `total_trials`: Total number of trials to record (`>= 0`, default: `0` = unlimited). When > 0, displays progress (`====  1/75 ====`) before each capture. Once all trials are completed, prints `==== FINISH ====` and waits for `q` + Enter to exit (or `/` + Enter to redo the final trial).

#### Hot Pixel Masking

On Linux, the program automatically checks for `config/hot_pixels.json` at startup:

1. If `config/hot_pixels.json` is found and non-empty, it waits **5 seconds** for sensor stabilization after starting the stream and applies the hot pixel mask **once** via V4L2.
2. Once ready, each **Enter** press records immediately for `-t` seconds without additional warm-up or cool-down delays while keeping the mask active.
3. On exit (`q` + Enter or `Ctrl+C`), the mask is cleared automatically.

If `config/hot_pixels.json` is not found (or empty), the 5-second wait is skipped and recording proceeds without a mask.

### 4. Hot Pixel Calibration

Before running the program with hot pixel masking, you need to identify the hot pixels on your sensor. Run the calibration script in a **light-shielded** environment:

```bash
# Run 5 measurements (default)
./scripts/calibrate_hot_pixels.sh

# Run 10 measurements for higher confidence
./scripts/calibrate_hot_pixels.sh -n 10
```

The script will:
1. Launch `metavision_active_pixel_detection` (press **Space** in the GUI to complete each measurement)
2. Repeat the measurement the specified number of times
3. Parse all results and identify pixels that appear in **every** measurement as hot pixels
4. Save the result to `config/hot_pixels.json`

You can also run the parser independently:

```bash
# Parse txt files from a directory
python3 scripts/parse_hot_pixels.py /path/to/txt_files/ -o config/hot_pixels.json

# Parse specific files
python3 scripts/parse_hot_pixels.py file1.txt file2.txt file3.txt -o config/hot_pixels.json
```

### 5. Decode the output file

```bash
metavision_evt3_raw_file_decoder /path/to/000.raw /path/to/000.csv
```

If you get like "Unknown command: metavision_evt3_raw_file_decoder", you have to compile the code first.

[Compiling C++ code samples](https://docs.prophesee.ai/stable/samples/compilation/compilation.html#chapter-samples-cpp-compilation)

1. `$ cd ~`
2. `$ cp -r /usr/local/share/metavision/standalone_samples/metavision_evt3_raw_file_decoder ~/`
3. `$ mkdir build && cd build`
4. `$ cmake .. -DCMAKE_BUILD_TYPE=Release`
5. `$ cmake --build . --config Release`

Finally, you can move the exe file to bin directory.
`$ sudo cp ./metavision_evt3_raw_file_decoder /usr/local/bin/`


Other decoders are here. [PROPHESEE Encoder/Decoder samples](https://docs.prophesee.ai/stable/samples/standalone.html)

## Notes

This repository is developed with reference to PROPHESEE's SDK, official documentation, and related public resources.

Referenced resources:

- https://docs.prophesee.ai/stable/get_started/get_started_cpp.html
- https://github.com/prophesee-ai/openeb

***

## Extra: Automating the camera setup

You can also automate the camera setup on boot with the following steps.

### 1. Register `genx320` in the OS configuration file

Open the configuration file:

```bash
sudo vi /boot/firmware/config.txt
```

Append the following lines to the end of the file:

```text
...
[cm5]
dtoverlay=dwc2,dr_mode=host

[all]
dtoverlay=genx320,cam0
```

### 2. Create a startup script

Create a script in your home directory:

```bash
vi ~/startup_camera.sh
```

Paste the following content into the file:

```bash
#!/bin/bash

cd /home/your-username # Replace this with your actual user name.
./rp5_setup_v4l.sh
```

Then make it executable:

```bash
chmod +x ~/startup_camera.sh
```

### 3. Create a systemd service

Create the service file:

```bash
sudo vi /etc/systemd/system/camera_setup.service
```

Add the following content:

```ini
[Unit]
Description=Raspberry Pi 5 Camera Setup Service
After=multi-user.target

[Service]
Type=oneshot
ExecStart=/home/your-username/startup_camera.sh
User=root
Group=root

[Install]
WantedBy=multi-user.target
```

Be sure to replace `your-username` with your actual user name.

### 4. Enable the service

Reload systemd:

```bash
sudo systemctl daemon-reload
```

Enable the service at boot:

```bash
sudo systemctl enable camera_setup.service
```

### 5. Reboot

```bash
sudo reboot
```
