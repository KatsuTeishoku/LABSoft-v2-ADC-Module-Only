//go:build !js
// +build !js

package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"log"
	"os"
	"os/signal"
	"sync"
	"time"

	"github.com/gorilla/websocket"
)

const (
	dataMagic   = 0x41444353 // 'ADCS'
	ctrlMagic   = 0x41444343 // 'ADCC'
	ctrlVersion = 1

	ctrlStart = 1
	ctrlStop  = 2
	ctrlSet   = 3
	ctrlRtt   = 4

	ctrlFlagContinuous = 0x1

	adcVref = 5.0

	sampleSizeBytes = 4
)

type ctrlFrame struct {
	Magic       uint32
	Version     uint16
	Opcode      uint16
	SampleRate  uint32
	SampleCount uint32
	Flags       uint32
}

func main() {
	// Replace with your Raspberry Pi Zero's IP address
	piIP := os.Getenv("LABSOFT_WS_URL")
	if piIP == "" {
		piIP = "ws://lab2pi0host.local:8080/ws"
	}
	url := piIP

	sampleCount := uint32(2000)
	targetFps := uint32(30)
	sampleRate := sampleCount * targetFps
	flags := uint32(0)
	printSamples := true

	log.Printf("Connecting to %s...", url)

	dialer := websocket.Dialer{Subprotocols: []string{"adc-stream"}}
	c, _, err := dialer.Dial(url, nil)
	if err != nil {
		log.Fatal("Dial error:", err)
	}
	defer c.Close()

	var writeMu sync.Mutex
	var clientSampleTotal uint32
	var lastRttMs float64

	if err := sendCtrl(c, &writeMu, ctrlSet, sampleRate, sampleCount, flags); err != nil {
		log.Printf("Control SET error: %v", err)
	}
	if err := sendCtrl(c, &writeMu, ctrlStart, 0, 0, 0); err != nil {
		log.Printf("Control START error: %v", err)
	}

	done := make(chan struct{})

	c.SetPongHandler(func(appData string) error {
		if len(appData) < 8 {
			return nil
		}
		pingNs := int64(binary.BigEndian.Uint64([]byte(appData[:8])))
		rttMs := float64(time.Since(time.Unix(0, pingNs))) / float64(time.Millisecond)
		lastRttMs = rttMs
		rtt10kMs := uint32(rttMs*10000 + 0.5)
		_ = sendCtrl(c, &writeMu, ctrlRtt, rtt10kMs, 0, 0)
		return nil
	})

	// Handle graceful shutdown on Ctrl+C
	interrupt := make(chan os.Signal, 1)
	signal.Notify(interrupt, os.Interrupt)

	go func() {
		defer close(done)
		for {
			msgType, message, err := c.ReadMessage()
			if err != nil {
				log.Println("Read error:", err)
				return
			}
			if msgType == websocket.BinaryMessage {
				parseBatch(message, printSamples, &clientSampleTotal, &lastRttMs)
			} else {
				log.Printf("Text message: %s", string(message))
			}
		}
	}()

	go func() {
		pingInterval := 2 * time.Second
		ticker := time.NewTicker(pingInterval)
		defer ticker.Stop()
		for {
			select {
			case <-done:
				return
			case <-ticker.C:
				writeMu.Lock()
				pingNs := time.Now().UnixNano()
				buf := make([]byte, 8)
				binary.BigEndian.PutUint64(buf, uint64(pingNs))
				_ = c.WriteControl(websocket.PingMessage, buf, time.Now().Add(time.Second))
				writeMu.Unlock()
			}
		}
	}()

	for {
		select {
		case <-done:
			return
		case <-interrupt:
			log.Println("Interrupt received, closing connection...")
			_ = sendCtrl(c, &writeMu, ctrlStop, 0, 0, 0)
			// Cleanly close the connection by sending a close message
			writeMu.Lock()
			err := c.WriteMessage(websocket.CloseMessage, websocket.FormatCloseMessage(websocket.CloseNormalClosure, ""))
			writeMu.Unlock()
			if err != nil {
				log.Println("Close error:", err)
				return
			}
			select {
			case <-done:
			case <-time.After(time.Second):
			}
			return
		}
	}
}

func sendCtrl(c *websocket.Conn, mu *sync.Mutex, opcode uint16, sampleRate, sampleCount, flags uint32) error {
	frame := ctrlFrame{
		Magic:       ctrlMagic,
		Version:     ctrlVersion,
		Opcode:      opcode,
		SampleRate:  sampleRate,
		SampleCount: sampleCount,
		Flags:       flags,
	}

	buf := new(bytes.Buffer)
	if err := binary.Write(buf, binary.BigEndian, frame); err != nil {
		return err
	}

	mu.Lock()
	err := c.WriteMessage(websocket.BinaryMessage, buf.Bytes())
	mu.Unlock()
	return err
}

func parseBatch(msg []byte, printSamples bool, clientTotal *uint32, lastRttMs *float64) {
	if len(msg) < 16 {
		return
	}
	magic := binary.BigEndian.Uint32(msg[0:4])
	if magic != dataMagic {
		return
	}
	rate := binary.BigEndian.Uint32(msg[4:8])
	count := binary.BigEndian.Uint32(msg[8:12])
	t0us := binary.BigEndian.Uint32(msg[12:16])
	if count < 1 {
		return
	}
	need := 16 + int(count)*4
	if need > len(msg) {
		return
	}

	if printSamples {
		batchStart := time.Now()
		for i := uint32(0); i < count; i++ {
			raw := binary.BigEndian.Uint32(msg[16+i*4 : 16+(i+1)*4])
			adc1Raw := adc12FromHalf((raw >> 16) & 0xFFFF)
			adc2Raw := adc12FromHalf(raw & 0xFFFF)
			adc1Bin := toBinary12(adc1Raw)
			adc2Bin := toBinary12(adc2Raw)
			sampleTime := t0us
			offsetUs := uint32(0)
			if rate > 0 {
				offsetUs = uint32((uint64(i) * 1000000) / uint64(rate))
				sampleTime = t0us + offsetUs
			}
			ts := batchStart.Add(time.Duration(offsetUs) * time.Microsecond).Format("2006-01-02 15:04:05.000000")
			sampTotal := *clientTotal
			*clientTotal = sampTotal + 1
			buffUsed := (*clientTotal) * sampleSizeBytes

			fmt.Printf("%s,%d,%d,%s,%.9f,%d,%s,%.9f,%d,%d,%.4f\n",
				ts,
				sampTotal,
				adc1Raw, adc1Bin, float64(adc1Raw)*adcVref/4096.0,
				adc2Raw, adc2Bin, float64(adc2Raw)*adcVref/4096.0,
				sampleTime, buffUsed, *lastRttMs)
		}
	}
}

func adc12FromHalf(half uint32) uint32 {
	if half&3 == 0 && half >= 0x1000 {
		return (half >> 2) & 0x0FFF
	}
	return half & 0x0FFF
}

func toBinary12(v uint32) string {
	var b [12]byte
	for i := 0; i < 12; i++ {
		shift := uint(11 - i)
		if ((v >> shift) & 1) != 0 {
			b[i] = '1'
		} else {
			b[i] = '0'
		}
	}
	return string(b[:])
}
