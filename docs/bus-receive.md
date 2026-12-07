# RS-485 receive model and fault hooks

A node starts at the line baud with an empty 256-entry receive FIFO.
`sfemu_bus_advance` fills the FIFO as wire bytes settle. Use
`sfemu_bus_receive` to drain it in order. A full FIFO preserves unread bytes
and drops new arrivals. `sfemu_bus_get_rx_stats` reports overruns and framing
errors. Wire callbacks observe the settled traffic before receive faults.

Set a receiver's baud with `sfemu_bus_set_rx_baud`. A mismatched receiver
produces complemented data tagged with a framing error. This models a UART
error and repeatable garbage at byte granularity. A wire collision retains
its separate collision flag. Framing errors count receive attempts, including
copies discarded when the FIFO is full.

P7.3 can set default drop, duplicate and bit-flip probabilities using
`sfemu_bus_set_noise`. Rates are integers from 0 to 1,000,000 parts per
million. The seed resets each receiver's stream and each configured directed
link's stream. `sfemu_bus_set_link_noise` replaces the rates for a
source/receiver pair and starts its stream from the current seed; a null
configuration returns that pair to the receiver's default stream. A
collision uses the wire record's source, the lowest-numbered participant.

Loss is evaluated first. For a surviving byte, the model applies any baud
error, flips one uniformly chosen bit when selected, and then queues one
copy or two identical copies. Both copies retain the original wire
timestamps and each consumes a FIFO entry. Configuration changes apply
when the wire record is delivered by `sfemu_bus_advance`. Transmitters
receive their own traffic only when echo was enabled at attach time.
