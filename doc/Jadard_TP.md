## 12C address
    0x68(7bit)
    8bit address write: 0xD0
    8bit address read:  0xD1

## Back mode (normal operation)
    read register
    step 1: command:            F2 AA 55 0F F0 68
    step 2: read instruction:   F3 <read address>

    write register
    step 1: command:            F2 AA 55 0F F0 68
    step 2: write instruction:  F2 <write address>

## Non backdoor mode (not normally used)
    read register
    step 1: command  0x20011120
    can directly output the register at 0x20011120
    (0x20011120 is where the cube's panels keep the touch report)

    write register
    step 1: command 0x40008078 03
    which directly writes 0x03 (??? how does this work? how does the chip know if it's a read or write???)

## Touch panel interrupt usage
    Interrupt triggers on falling edge, and is auto cleared, while touch is detected, interrupt is continuously re-triggered.

## Other address
    Chip ID:    0x40008076 (read only, return 0x9032 (0x9084 on the cube's panels), can be used to check for for liveliness)
    Soft reset: 0x40008004 (write with value 0xA5 to soft reset chip)
    Por init:   0x40008081 (write with value 0x00 to refresh touch panel parameters)

    note: Por init and system soft reset should be used together to reset the chip and refresh touch panel data.

## Touch report (checked on the cube's panels)
    Read 60 bytes at 0x20011120 (backdoor read, one combined transfer)
    byte 0          number of fingers down
    bytes 1..2      00 ff
    bytes 3 + 5*i   point i (0..9): x_hi x_lo y_hi y_lo w, panel pixels 0..719
                    ff ff ff ff 01 when the slot is empty
                    w was 01 or 02 under a finger (size? not used)
    e.g. one finger near top-left:     01 00 ff | 00 33 00 30 01 | ff ff ff ff 01 ...  (51, 48)
         one finger near bottom-right: 01 00 ff | 02 7d 02 99 01 | ...                 (637, 665)
         one finger in the middle:     01 00 ff | 01 71 01 70 02 | ...                 (369, 368)
         two fingers:                  02 00 ff | 00 46 00 5d 02 | 02 90 02 a4 01 | ... (70, 93), (656, 676)
    Reads from the kernel driver longer than 16 bytes return byte 0 repeated
    (i2ctransfer reads all 53 at once fine), so the driver reads in 16-byte pieces.
    The driver reads only the first 48 bytes (9 points): with 10 fingers down byte 0
    says 0a, but the 10th point never read back right.
