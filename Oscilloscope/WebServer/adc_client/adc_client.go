/*
 * GoLang WebSocket client for Raspberry Pi ADC streaming
 *
 * Copyright (c) 2024 Jeremy P Bentham
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * v0.10 JPB 17/3/24 Initial release
 */

package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"github.com/gorilla/websocket"
)

// ADCData represents the JSON data received from the server
type ADCData struct {
	SampTotal uint32  `json:"samp_total"`
	Adc1Val   uint16  `json:"adc1_val"`
	Adc1Bin   string  `json:"adc1_bin"`
	Adc1Vol   float64 `json:"adc1_vol"`
	Adc2Val   uint16  `json:"adc2_val"`
	Adc2Bin   string  `json:"adc2_bin"`
	Adc2Vol   float64 `json:"adc2_vol"`
	Elapsed   uint32  `json:"elapsed"`
	BuffUsed  uint32  `json:"buff_used"`
}

var (
	addr     = flag.String("addr", "localhost:8080", "server address")
	protocol = flag.String("protocol", "adc-stream", "WebSocket protocol")
)

func main() {
	flag.Parse()

	// Connect to WebSocket server
	dialer := websocket.Dialer{
		HandshakeTimeout: 10 * time.Second,
		Subprotocols:     []string{*protocol},
	}

	conn, resp, err := dialer.Dial(fmt.Sprintf("ws://%s", *addr), http.Header{})
	if err != nil {
		log.Fatalf("Failed to connect: %v", err)
	}
	defer conn.Close()

	if resp.StatusCode != http.StatusSwitchingProtocols {
		log.Fatalf("Unexpected response status: %s", resp.Status)
	}

	fmt.Printf("Connected to WebSocket server at %s\n", *addr)
	fmt.Println("=============================================")

	// Handle interrupt signals
	interrupt := make(chan os.Signal, 1)
	signal.Notify(interrupt, os.Interrupt, syscall.SIGTERM)

	// Channel for received data
	done := make(chan struct{})

	// Goroutine to read messages
	go func() {
		defer close(done)
		for {
			_, message, err := conn.ReadMessage()
			if err != nil {
				log.Printf("Read error: %v", err)
				return
			}

			var data ADCData
			if err := json.Unmarshal(message, &data); err != nil {
				log.Printf("JSON parse error: %v", err)
				continue
			}

			// Display data in tabular format
			displayADCData(data)
		}
	}()

	// Wait for interrupt
	select {
	case <-done:
	case <-interrupt:
		log.Println("Received interrupt, closing connection...")
		// Send close message
		err := conn.WriteMessage(websocket.CloseMessage, websocket.FormatCloseMessage(websocket.CloseNormalClosure, ""))
		if err != nil {
			log.Printf("Write close error: %v", err)
		}
		// Wait for goroutine to finish
		select {
		case <-done:
		case <-time.After(time.Second):
		}
	}

	fmt.Println("\nConnection closed")
}

func displayADCData(data ADCData) {
	// Clear console (works on most terminals)
	fmt.Print("\033[H\033[2J")

	// Print header
	fmt.Println("=============================================")
	fmt.Printf("%-10s %-8s %-13s %-12s %-8s %-13s %-12s %-10s %-10s\n",
		"samp_total", "adc1_val", "adc1_bin", "ADC_VOLTAGE",
		"adc2_val", "adc2_bin", "ADC_VOLTAGE", "elapsed", "buff_used")
	fmt.Println("=============================================")

	// Print data
	fmt.Printf("%-10d %-8d %-13s %-12.9f %-8d %-13s %-12.9f %-10d %-10d\n",
		data.SampTotal,
		data.Adc1Val,
		data.Adc1Bin,
		data.Adc1Vol,
		data.Adc2Val,
		data.Adc2Bin,
		data.Adc2Vol,
		data.Elapsed,
		data.BuffUsed)
	fmt.Println("=============================================")
}
