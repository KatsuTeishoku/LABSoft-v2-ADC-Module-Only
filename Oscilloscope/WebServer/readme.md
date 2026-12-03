# Raspberry Pi ADC Streaming System

This project implements a complete ADC streaming system for Raspberry Pi, consisting of:

1. A Libwebsockets-based WebSocket server for streaming ADC data
2. A GoLang WebSocket client for displaying data in a terminal
3. A web client with HTML/JavaScript for use in browsers like Microsoft Edge

## Prerequisites

### Raspberry Pi Server

- Raspberry Pi Zero (or other compatible model)
- ADC module (e.g., MCP3202 or similar)
- Libwebsockets library installed (`sudo apt install libwebsockets-dev`)

### Windows Client

- GoLang installed (for the command-line client)
- Microsoft Edge or other modern browser (for the web client)

## Files

### C Server Files

- `rpi_websocket_server.c` - Libwebsockets-based WebSocket server
- `rpi_adc_stream.c` - Original ADC streaming implementation (included for reference)
- `rpi_dma_utils.c` and `rpi_dma_utils.h` - DMA utility functions
- `Makefile` - Compilation instructions

### Go Client Files

- `adc_client.go` - GoLang WebSocket client
- `adc_client.exe` - Compiled Windows executable

### Web Client Files

- `adc_web_client.html` - HTML/JavaScript web client

## Compilation

### On Raspberry Pi (Server)

```bash
# Compile all C programs
make all

# Or compile just the WebSocket server
make rpi_websocket_server
```

### On Windows (Client)

```cmd
# Compile the Go client
go build -o adc_client.exe adc_client.go
```

## Usage

### Starting the Server

1. On your Raspberry Pi, connect the ADC module to SPI pins
2. Run the WebSocket server:

```bash
sudo ./rpi_websocket_server
```

### Running the Go Client

```cmd
# For local server (if running on same machine)
adc_client.exe

# For remote server
adc_client.exe -addr 192.168.1.100:8080
```

### Using the Web Client

1. Open `adc_web_client.html` in Microsoft Edge (or any modern browser)
2. Click the "Connect" button
3. Enter the server address (e.g., `ws://192.168.1.100:8080`)
4. The data will start streaming in the table

## Data Format

The WebSocket server streams data in JSON format with the following fields:

| Field | Description |
|-------|-------------|
| samp_total | Total number of samples taken |
| adc1_val | Raw ADC1 value (12-bit) |
| adc1_bin | ADC1 value in binary string format |
| adc1_vol | ADC1 voltage (calculated from adc1_val) |
| adc2_val | Raw ADC2 value (12-bit) |
| adc2_bin | ADC2 value in binary string format |
| adc2_vol | ADC2 voltage (calculated from adc2_val) |
| elapsed | Time taken for the sample in microseconds |
| buff_used | Total buffer usage in bytes |

## RNDIS Gadget Setup

To use the RNDIS gadget for network connectivity:

1. Enable RNDIS gadget mode on the Raspberry Pi
2. Connect the Pi to your Windows 11 PC via USB
3. The Pi will appear as a network device
4. Use the assigned IP address to connect to the WebSocket server

## Notes

- The server listens on port 8080 by default
- Data is streamed at approximately 100 Hz
- The web client will automatically reconnect if the connection is lost
- The Go client provides a terminal-based display with real-time updates

## License

Copyright (c) 2024 Jeremy P Bentham

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
