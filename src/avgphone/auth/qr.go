// SPDX-License-Identifier: GPL-2.0-only
// Pure-Go ISO/IEC 18004 QR Code (Versions 1..5, Level L, Byte mode) SVG renderer.
// Avoids any external dependency while producing crisp scannable pairing QR codes.
package auth

import (
	"errors"
	"fmt"
	"strings"
)

type qrVersionSpec struct {
	version    int
	size       int
	dataBytes  int
	eccBytes   int
	alignCoord int // 0 for version 1
}

var qrSpecs = []qrVersionSpec{
	{version: 1, size: 21, dataBytes: 19, eccBytes: 7, alignCoord: 0},
	{version: 2, size: 25, dataBytes: 34, eccBytes: 10, alignCoord: 18},
	{version: 3, size: 29, dataBytes: 55, eccBytes: 15, alignCoord: 22},
	{version: 4, size: 33, dataBytes: 80, eccBytes: 20, alignCoord: 26},
	{version: 5, size: 37, dataBytes: 108, eccBytes: 26, alignCoord: 30},
}

// RenderQRSVG encodes text as a QR Code (ECC Level L) and returns an SVG image.
func RenderQRSVG(text string) (string, error) {
	payload := []byte(text)
	var spec qrVersionSpec
	found := false
	for _, s := range qrSpecs {
		// Byte mode header: 4 bits mode + 8 bits len + 4 bits terminator = 2 bytes overhead
		if len(payload)+2 <= s.dataBytes {
			spec = s
			found = true
			break
		}
	}
	if !found {
		return "", errors.New("QR-Text zu lang")
	}

	// Build bit stream: mode 0100 (byte), 8-bit length, payload bytes, terminator, pad.
	bits := make([]byte, 0, spec.dataBytes*8)
	appendBits := func(val, count int) {
		for i := count - 1; i >= 0; i-- {
			bits = append(bits, byte((val>>i)&1))
		}
	}
	appendBits(0b0100, 4)
	appendBits(len(payload), 8)
	for _, b := range payload {
		appendBits(int(b), 8)
	}
	rem := spec.dataBytes*8 - len(bits)
	if rem > 4 {
		rem = 4
	}
	appendBits(0, rem)
	for len(bits)%8 != 0 {
		bits = append(bits, 0)
	}
	data := make([]byte, 0, spec.dataBytes)
	for i := 0; i < len(bits); i += 8 {
		var v byte
		for j := 0; j < 8; j++ {
			v = (v << 1) | bits[i+j]
		}
		data = append(data, v)
	}
	padBytes := [2]byte{0xEC, 0x11}
	for i := 0; len(data) < spec.dataBytes; i++ {
		data = append(data, padBytes[i%2])
	}

	ecc := rsCompute(data, spec.eccBytes)
	codewords := append(data, ecc...)

	n := spec.size
	modules := make([][]bool, n)
	function := make([][]bool, n)
	for y := 0; y < n; y++ {
		modules[y] = make([]bool, n)
		function[y] = make([]bool, n)
	}

	setFn := func(x, y int, dark bool) {
		if x >= 0 && x < n && y >= 0 && y < n {
			modules[y][x] = dark
			function[y][x] = true
		}
	}

	// Finder patterns + separators
	drawFinder := func(cx, cy int) {
		for dy := -4; dy <= 4; dy++ {
			for dx := -4; dx <= 4; dx++ {
				ax, ay := dx, dy
				if ax < 0 {
					ax = -ax
				}
				if ay < 0 {
					ay = -ay
				}
				d := ax
				if ay > d {
					d = ay
				}
				dark := d != 2 && d != 4
				setFn(cx+dx, cy+dy, dark)
			}
		}
	}
	drawFinder(3, 3)
	drawFinder(n-4, 3)
	drawFinder(3, n-4)

	// Alignment pattern (version >= 2)
	if spec.alignCoord > 0 {
		c := spec.alignCoord
		for dy := -2; dy <= 2; dy++ {
			for dx := -2; dx <= 2; dx++ {
				ax, ay := dx, dy
				if ax < 0 {
					ax = -ax
				}
				if ay < 0 {
					ay = -ay
				}
				d := ax
				if ay > d {
					d = ay
				}
				setFn(c+dx, c+dy, d != 1)
			}
		}
	}

	// Timing patterns
	for i := 0; i < n; i++ {
		if !function[6][i] {
			setFn(i, 6, i%2 == 0)
		}
		if !function[i][6] {
			setFn(6, i, i%2 == 0)
		}
	}

	// Reserve format info areas + dark module
	for i := 0; i <= 8; i++ {
		if !function[8][i] {
			setFn(i, 8, false)
		}
		if !function[i][8] {
			setFn(8, i, false)
		}
	}
	for i := n - 8; i < n; i++ {
		setFn(i, 8, false)
		setFn(8, i, false)
	}
	setFn(8, n-8, true)

	// Place data + ECC bits in zigzag columns
	bitIdx := 0
	totalBits := len(codewords) * 8
	upward := true
	for right := n - 1; right >= 1; right -= 2 {
		if right == 6 {
			right = 5
		}
		for vert := 0; vert < n; vert++ {
			y := vert
			if upward {
				y = n - 1 - vert
			}
			for j := 0; j < 2; j++ {
				x := right - j
				if function[y][x] {
					continue
				}
				dark := false
				if bitIdx < totalBits {
					dark = ((codewords[bitIdx/8] >> uint(7-(bitIdx%8))) & 1) != 0
					bitIdx++
				}
				modules[y][x] = dark
			}
		}
		upward = !upward
	}

	// Apply Mask 0 ((x+y)%2 == 0) and write Level-L Mask-0 format bits (0x77C4 -> 111011111000100)
	for y := 0; y < n; y++ {
		for x := 0; x < n; x++ {
			if !function[y][x] && (x+y)%2 == 0 {
				modules[y][x] = !modules[y][x]
			}
		}
	}
	const fmtBits = 0x77C4 // ECC Level L (01), Mask 0 (000), BCH + XOR 0x5412
	for i := 0; i <= 5; i++ {
		modules[8][i] = ((fmtBits >> uint(14-i)) & 1) != 0
	}
	modules[8][7] = ((fmtBits >> 8) & 1) != 0
	modules[8][8] = ((fmtBits >> 7) & 1) != 0
	modules[7][8] = ((fmtBits >> 6) & 1) != 0
	for i := 9; i < 15; i++ {
		modules[14-i][8] = ((fmtBits >> uint(14-i)) & 1) != 0
	}
	for i := 0; i < 8; i++ {
		modules[8][n-1-i] = ((fmtBits >> uint(i)) & 1) != 0
	}
	for i := 8; i < 15; i++ {
		modules[n-15+i][8] = ((fmtBits >> uint(i)) & 1) != 0
	}

	// Render crisp SVG with 4-module quiet zone
	const quiet = 4
	vb := n + quiet*2
	var b strings.Builder
	fmt.Fprintf(&b, `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" shape-rendering="crispEdges" role="img" aria-label="Kopplungs-QR-Code">`, vb, vb)
	fmt.Fprintf(&b, `<rect width="%d" height="%d" fill="#F3F8FC"/>`, vb, vb)
	b.WriteString(`<path fill="#0D1B26" d="`)
	for y := 0; y < n; y++ {
		for x := 0; x < n; x++ {
			if modules[y][x] {
				fmt.Fprintf(&b, "M%d,%dh1v1h-1z", x+quiet, y+quiet)
			}
		}
	}
	b.WriteString(`"/></svg>`)
	return b.String(), nil
}

func gfMul(a, b byte) byte {
	var res byte
	for i := 0; i < 8; i++ {
		if b&1 != 0 {
			res ^= a
		}
		hi := a & 0x80
		a <<= 1
		if hi != 0 {
			a ^= 0x1D // x^8 + x^4 + x^3 + x^2 + 1
		}
		b >>= 1
	}
	return res
}

func rsCompute(data []byte, eccLen int) []byte {
	gen := make([]byte, eccLen)
	gen[eccLen-1] = 1
	var root byte = 1
	for i := 0; i < eccLen; i++ {
		for j := 0; j < eccLen; j++ {
			gen[j] = gfMul(gen[j], root)
			if j+1 < eccLen {
				gen[j] ^= gen[j+1]
			}
		}
		root = gfMul(root, 2)
	}
	rem := make([]byte, eccLen)
	for _, b := range data {
		factor := b ^ rem[0]
		copy(rem, rem[1:])
		rem[eccLen-1] = 0
		for j := 0; j < eccLen; j++ {
			rem[j] ^= gfMul(gen[j], factor)
		}
	}
	return rem
}
