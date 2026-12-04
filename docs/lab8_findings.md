Software structure: the PIO interrupt calls `can2040_cb`, which only copies the
frame into a FreeRTOS queue with `xQueueSendToBackFromISR`. It never blocks or
prints. The slow work like `printf` and counting happens in `rx_task`, in thread
context.

## Activity 1: Send and Receive

Board A sent ID `0x200` once per second. Each frame had 8 bytes, with a counter
in byte 0. Board B received and logged every frame:

```
RX id=0x200 dlc=8 data=17 00 00 00 00 00 00 00
RX id=0x200 dlc=8 data=18 00 00 00 00 00 00 00
RX id=0x200 dlc=8 data=19 00 00 00 00 00 00 00
```

We didn't lose any frames. The counter matched B's receive count, and A's
count of acknowledged transmits went up once per second.

When the sender was the only node on the bus, it retried about 3,900 times per
second and none of its frames went through. `tx_ok` stayed at 0, with one error
per attempt. That's because a CAN frame needs another node to drive the ACK
slot. With nobody there, the sender sees an ACK error and retransmits on its
own. Once we connected board B, it dropped to exactly one successful transmit
per second.

### Electrical observations

| Signal | Recessive, logic 1, idle | Dominant, logic 0 |
|---|---|---|
| CANH | about 2.4 V | about 3.4 V |
| CANL | about 2.46 V | about 0.62 V |
| Pico TX, GPIO 5 | 3.26 V | about 0 V |

- The scope measured the bit rate at 502 to 507 kbps, and the shortest pulse
  was 2.0 µs. That's one bit at 500 kbit/s.
- A full 8-byte frame took about 230 µs on the bus.
- The bus is differential. On a dominant bit, CANH and CANL move in opposite
  directions, and they come back together when the bus is recessive. The Pico
  TX pin is a single-ended 0 to 3.3 V signal, and TX low produces a dominant bus
  state.
- You can see bit stuffing. The data bytes are mostly `0x00`, which is dominant,
  so narrow recessive pulses show up every 5 bits, about every 10 µs. These are
  stuff bits, and they keep the receivers in sync.
- The edges aren't symmetric. Dominant edges are sharp because the transceiver
  drives them. Recessive edges take a few µs to settle, because nothing drives
  the recessive state and the lines only get pulled back together through the
  termination and bias resistors. The slow settling suggests our termination
  was weaker than the usual 60 Ω, but communication was still reliable.

#### Scope captures

CANH in green on channel 2 and CANL in yellow on channel 1, at 2 µs/div. The two
lines move in opposite directions on dominant bits. The X1 to X2 cursors span
6.000 µs, which is 3 bits. The shortest period is 4.0 µs, one dominant bit plus
one recessive bit.

![CANH and CANL, individual bits](img/act1_canh_canl_bits.jpg)

One complete frame at 50 µs/div. The bit rate measures 502 kbps. CANL sits at
2.46 V when recessive and drops to 0.62 V when dominant. The evenly spaced
recessive pulses are stuff bits in the mostly-zero data field. The whole frame
takes about 230 µs.

![One full CAN frame on CANH/CANL](img/act1_full_frame.jpg)

The Pico TX pin in yellow on GPIO 5, next to CANH in green, at 5 µs/div. TX
switches between 0 and 3.26 V, and the bit rate measures 506.7 kbps. When TX
goes low, CANH goes high. Dominant edges are sharp, and recessive edges settle
slowly.

![Pico TX vs CANH](img/act1_tx_vs_canh.jpg)

One dominant bit at 500 ns/div. We took this one during Activity 2, with the
babbler at a 400 µs delay, but a single bit looks the same either way. The bit
is about 2.0 µs wide, and the scope averaged 505.5 kbps over 2,105 edges. CANH
follows TX after a short delay through the transceiver. There's ringing on the
TX edges, and after the bit, CANH slowly returns to the recessive level. The
negative Min reading on channel 1 comes from undershoot on the edges, not from the real
signal level.

![Single dominant bit, TX vs CANH](img/act1_single_bit.jpg)

## Activity 2: Babbling Node

Both boards transmit and receive.

| Node | CAN ID | Behavior |
|---|---|---|
| Babbler | `0x010`, high priority | Keeps the can2040 TX queue full and transmits back to back |
| Periodic | `0x300`, low priority | One frame every 100 ms, so 10 frames per second |

The lower ID wins arbitration. Both nodes start sending the ID at the same time,
and the first bit where one sends a dominant 0 and the other a recessive 1
decides who wins. The loser stops transmitting, keeps listening, and tries again
after the frame. No frame gets destroyed along the way.

### Results of the busy-wait sweep

`BABBLE_DELAY_US` is a busy-wait the babbler runs after it queues each frame.
All rates are per second, taken from the status output on both boards.

| Babbler delay in µs | Babbler frames/s | Periodic node attempts/s | Periodic frames sent/s, target 10 | Periodic frames received by babbler/s |
|---|---|---|---|---|
| 0   | about 4045 | about 4045 | 0–1 | 0–2 |
| 50  | about 4045 | about 4045 | 0 | 0 |
| 100 | about 4045 | about 4045 | 0 | 0–1 |
| 150 | about 4045 | about 4045 | 0 | 0 |
| 200 | about 4045 | about 4045 | 0–1 | 0 |
| 220 | about 4045 | about 4045 | 0 | 0 |
| 240 | about 3830 | 11 | 10 | 10 |
| 260 | about 3588 | 10 | 10 | 10 |
| 300 | about 3138 | 10–12 | 10 | 10 |
| 400 | about 2388 | 10 | 10 | 10 |

### Observations

- With any delay up to 220 µs, the bus was just too flooded. The babbler sent
  about 4,045 frames per second, one every 247 µs or so, which is roughly one
  frame plus the gap between frames. The bus was never idle. The periodic node
  tried before every babbler frame, about 4,045 times a second, and lost
  arbitration every single time, so almost none of its frames got out. Its
  4-slot transmit queue filled up and new frames got rejected, which you can see
  in `txq_full` going up by 10 every second.
- Nothing reported an error while this was happening. As far as the bus is
  concerned, the babbler is doing everything right. Arbitration works the way
  it's supposed to, and nothing stops the highest-priority node from taking all
  the bandwidth. That's the failure mode of a babbling node: one broken
  high-priority node can shut out every lower-priority node on the bus.
- Somewhere between 220 µs and 240 µs, things changed all at once. At 240 µs,
  the periodic node got all 10 frames per second through on the first or second
  try. The cutoff lines up with how long one frame takes on the bus, about 230
  to 250 µs. Once the babbler waits longer than that, its transmit queue runs
  empty, so right after each babbler frame there's a moment when it has nothing
  to send, and the periodic node wins the next arbitration. Below the cutoff,
  the babbler always has a frame ready and wins every time.
- Even past the cutoff, the babbler still used most of the bus, somewhere
  between 2,400 and 3,800 frames per second. The low-priority traffic only
  needed a small gap after each frame.

#### Scope capture: babbler at 0 µs delay

Babbler TX in yellow on GPIO 5 and CANH in green, at 5 µs/div. The bit rate
measures 506.3 kbps. Since the babbler never stops, the scope keeps
retriggering, and bits from lots of back-to-back frames get drawn on top of
each other. TX switches between 0 and 3.26 V, and CANH follows it between about
2.4 V and 3.4 V.

![Babbling node, 0 µs delay](img/act2_babbler_delay0.jpg)

## Fallacies of Distributed Computing

- The network is reliable: one misbehaving node took the bus away from every
  other node, and nothing reported an error.
- Bandwidth is infinite: at 500 kbit/s, the bus only fits about 4,000 8-byte
  frames per second, and one node can use all of them.
- Latency is zero: how long a low-priority frame waits depends entirely on
  higher-priority traffic, and here it waited forever.
- The network is homogeneous: the nodes trust each other to share the bus
  fairly, and CAN itself doesn't enforce any fairness or rate limit.
