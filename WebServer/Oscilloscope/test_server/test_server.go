/*
 * Simple test WebSocket server for testing the client
 *
 * This is a basic server that sends mock ADC data to connected clients.
 * It's designed to run on Windows/Linux for testing the client code without
 * requiring the actual Raspberry Pi hardware.
 */

package main

import (
	"encoding/json"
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

var upgrader = websocket.Upgrader{
	CheckOrigin:  func(r *http.Request) bool { return true },
	Subprotocols: []string{"adc-stream"},
}

var sampTotal uint32

func adcHandler(w http.ResponseWriter, r *http.Request) {
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Println("Upgrade error:", err)
		return
	}
	defer conn.Close()

	log.Println("Client connected")
	defer log.Println("Client disconnected")

	// Send mock ADC data
	ticker := time.NewTicker(100 * time.Millisecond) // ~10 Hz
	defer ticker.Stop()

	for {
		select {
		case <-ticker.C:
			sampTotal++
			data := ADCData{
				SampTotal: sampTotal,
				Adc1Val:   uint16(1000 + sampTotal*2),
				Adc1Bin:   fmt.Sprintf("%012b", 1000+sampTotal*2),
				Adc1Vol:   (float64(1000+sampTotal*2) * 5.0) / 4096.0,
				Adc2Val:   uint16(2000 + sampTotal*3),
				Adc2Bin:   fmt.Sprintf("%012b", 2000+sampTotal*3),
				Adc2Vol:   (float64(2000+sampTotal*3) * 5.0) / 4096.0,
				Elapsed:   uint32(1000 + sampTotal*5),
				BuffUsed:  uint32(sampTotal * 4),
			}

			message, err := json.Marshal(data)
			if err != nil {
				log.Println("Marshal error:", err)
				continue
			}

			err = conn.WriteMessage(websocket.TextMessage, message)
			if err != nil {
				log.Println("Write error:", err)
				return
			}

		case <-time.After(30 * time.Second):
			log.Println("Connection timeout")
			return

		}
	}
}

func main() {
	log.Println("Test ADC WebSocket Server v0.10")
	log.Printf("Listening on :%d...", 8080)

	http.HandleFunc("/", adcHandler)

	// Start server in goroutine
	serverErr := make(chan error, 1)
	go func() {
		serverErr <- http.ListenAndServe(":8080", nil)
	}()

	// Handle shutdown signals
	signalChan := make(chan os.Signal, 1)
	signal.Notify(signalChan, os.Interrupt, syscall.SIGTERM)

	select {
	case err := <-serverErr:
		log.Fatal("Server error:", err)
	case <-signalChan:
		log.Println("Shutting down server...")
	}
}
