# Build and run the ADC module server on the Raspberry Pi.
#
#   make            build rpi_adc_stream_web
#   make run        start it on port 8080. Ctrl+C stops it
#   make clean
#
#   SCOPE_ARGS="-W -H -K 12500000 -N 2000 -R 100000" make run

SCOPE_ARGS ?= -W -H -K 12500000 -N 2000 -R 200000

.PHONY: all run clean

all:
	$(MAKE) -C Oscilloscope

run: all
	cd Oscilloscope && sudo ./rpi_adc_stream_web $(SCOPE_ARGS)

clean:
	$(MAKE) -C Oscilloscope clean
