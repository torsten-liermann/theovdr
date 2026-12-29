// SPDX-License-Identifier: GPL-2.0-only
// DVB-C programme tables. Do not mix versions, neighbouring multiplexes or
// sections from different sub-tables when deciding a tune is complete.
package cable

import "encoding/binary"

type tuning struct{ KHz, QAM, Rate int }

func word(p []byte) int  { return int(binary.BigEndian.Uint16(p)) }
func pidOf(p []byte) int { return word(p) & 8191 }
func l12(p []byte) int   { return word(p) & 4095 }
func crc(b []byte) uint32 {
	c := uint32(0xffffffff)
	for _, x := range b {
		c ^= uint32(x) << 24
		for i := 0; i < 8; i++ {
			if c&0x80000000 != 0 {
				c = c<<1 ^ 0x04c11db7
			} else {
				c <<= 1
			}
		}
	}
	return c
}

func descriptors(b []byte, visit func(byte, []byte)) bool {
	for len(b) > 0 {
		if len(b) < 2 || int(b[1])+2 > len(b) {
			return false
		}
		n := 2 + int(b[1])
		visit(b[0], b[2:n])
		b = b[n:]
	}
	return true
}
func decimal(b []byte, digits int) int {
	n := 0
	for i := 0; i < digits; i++ {
		digit := int(b[i/2]>>uint(4*(1-i%2))) & 15
		if digit > 9 {
			return -1
		}
		n = n*10 + digit
	}
	return n
}
func cable(d []byte) (tuning, bool) {
	if len(d) != 11 || d[6] < 1 || d[6] > 5 {
		return tuning{}, false
	}
	raw := decimal(d, 8)
	kHz := raw / 10
	rate := decimal(d[7:], 7) * 100
	if raw%10 != 0 || kHz < 47000 || kHz > 1002000 || rate < 1000000 || rate > 7200000 || rate%200 != 0 {
		return tuning{}, false
	}
	return tuning{kHz, 8 << d[6], rate}, true
}

// A partial descriptor loop must not shorten the set of expected frequencies.
func networkPlan(sections [][]byte, seen map[tuning]bool) bool {
	for _, section := range sections {
		if len(section) < 16 {
			return false
		}
		b := section[:len(section)-4]
		i := 10 + l12(b[8:])
		if i+2 > len(b) || i+2+l12(b[i:]) != len(b) || !descriptors(b[10:i], func(byte, []byte) {}) {
			return false
		}
		for i += 2; i < len(b); {
			if i+6 > len(b) {
				return false
			}
			end := i + 6 + l12(b[i+4:])
			ok := true
			if end > len(b) || !descriptors(b[i+6:end], func(tag byte, d []byte) {
				if tag == 0x44 {
					t, valid := cable(d)
					if !valid {
						ok = false
						return
					}
					seen[t] = true
				}
			}) || !ok {
				return false
			}
			i = end
		}
	}
	return true
}
