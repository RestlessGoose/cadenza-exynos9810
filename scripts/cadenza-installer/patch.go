// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"bytes"
	"compress/bzip2"
	"encoding/binary"
	"errors"
	"io"
)

var badPatch = errors.New("invalid BSDIFF40 patch")

// BSDIFF40 uses little-endian sign-magnitude words, including relative seeks.
func number(b []byte) int64 {
	n := int64(binary.LittleEndian.Uint64(b))
	if n < 0 {
		return -(n & (1<<63 - 1))
	}
	return n
}

// Decode the three streams directly into the final image. Bound all offsets
// before slicing, including seeks which can move outside the reference.
func reconstruct(old, patch []byte, size int64) ([]byte, error) {
	if len(patch) < 32 || string(patch[:8]) != "BSDIFF40" || number(patch[24:]) != size ||
		size <= 0 || size > limit {
		return nil, badPatch
	}
	ctrlLen, diffLen := number(patch[8:]), number(patch[16:])
	payload := patch[32:]
	if ctrlLen <= 0 || ctrlLen > int64(len(payload)) || diffLen <= 0 || diffLen > int64(len(payload))-ctrlLen {
		return nil, badPatch
	}
	stream := func(p []byte) io.Reader { return bzip2.NewReader(bytes.NewReader(p)) }
	ctrl := stream(payload[:ctrlLen])
	diff := stream(payload[ctrlLen : ctrlLen+diffLen])
	extra := stream(payload[ctrlLen+diffLen:])
	out := make([]byte, size)
	var pos, src int64
	var triple [24]byte
	for pos < size {
		if _, err := io.ReadFull(ctrl, triple[:]); err != nil {
			return nil, badPatch
		}
		add, copyLen, seek := number(triple[:]), number(triple[8:]), number(triple[16:])
		if add < 0 || add > size-pos || copyLen < 0 || copyLen > size-pos-add ||
			seek < -2*limit || seek > 2*limit {
			return nil, badPatch
		}
		block := out[pos : pos+add]
		if _, err := io.ReadFull(diff, block); err != nil {
			return nil, badPatch
		}
		for i := range block {
			j := src + int64(i)
			if j >= 0 && j < int64(len(old)) {
				block[i] += old[j]
			}
		}
		pos += add
		if _, err := io.ReadFull(extra, out[pos:pos+copyLen]); err != nil {
			return nil, badPatch
		}
		pos += copyLen
		src += add + seek
		if src < -limit || src > 2*limit {
			return nil, badPatch
		}
	}
	for _, r := range []io.Reader{ctrl, diff, extra} {
		if n, err := r.Read(triple[:1]); n != 0 || err != io.EOF {
			return nil, badPatch
		}
	}
	return out, nil
}
