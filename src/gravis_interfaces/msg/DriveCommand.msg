uint8 STOP=0
uint8 PRESS=1
uint8 RENEW=2

uint8 FORWARD=1
uint8 BACKWARD=2
uint8 LEFT=3
uint8 RIGHT=4

uint8 action
uint8 direction
uint8 pwm
uint64 generation
uint64 hold_id
# CLOCK_MONOTONIC on the Pi. Driver and gateway run on the same host.
int64 expires_ns
