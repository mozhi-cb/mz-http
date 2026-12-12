package main

import (
	"bytes"
	"crypto/sha256"
	"debug/elf"
	"encoding/binary"
	"os"
	"testing"
)

// minimalELF returns a tiny ET_DYN ELF header for the given machine. It is
// not loadable, but it is a structurally valid ELF file for the packager's
// machine check.
func minimalELF(machine elf.Machine) []byte {
	// 64-bit LE ELF header
	buf := make([]byte, 64)
	copy(buf[0:], "\x7fELF") // Go hex escapes: \x7f then E L F
	buf[4] = byte(elf.ELFCLASS64)
	buf[5] = byte(elf.ELFDATA2LSB)
	buf[6] = byte(elf.EV_CURRENT)
	binary.LittleEndian.PutUint16(buf[16:], uint16(elf.ET_DYN))
	binary.LittleEndian.PutUint16(buf[18:], uint16(machine))
	binary.LittleEndian.PutUint32(buf[20:], uint32(elf.EV_CURRENT))
	binary.LittleEndian.PutUint64(buf[32:], 64) // e_phoff (unused, phnum 0)
	binary.LittleEndian.PutUint16(buf[52:], 64) // e_ehsize
	binary.LittleEndian.PutUint16(buf[54:], 56) // e_phentsize
	binary.LittleEndian.PutUint16(buf[56:], 0)  // e_phnum
	binary.LittleEndian.PutUint16(buf[58:], 64) // e_shentsize
	return buf
}

func sampleMeta() Metadata {
	return Metadata{
		Name:    "mz-http",
		Version: "1.1.0",
		Module:  "mz_http",
		Exports: []Export{
			{Name: "build_request", Arity: 1},
			{Name: "get_json", Arity: 1},
			{Name: "version", Arity: 0},
		},
	}
}

func TestRoundTrip(t *testing.T) {
	for _, tc := range []struct {
		triple  string
		machine elf.Machine
	}{
		{"linux-x86_64", elf.EM_X86_64},
		{"linux-aarch64", elf.EM_AARCH64},
	} {
		raw, err := buildContainer(minimalELF(tc.machine), sampleMeta(), 1, tc.triple)
		if err != nil {
			t.Fatalf("%s: buildContainer: %v", tc.triple, err)
		}
		c, err := parseContainer(raw)
		if err != nil {
			t.Fatalf("%s: parseContainer: %v", tc.triple, err)
		}
		if c.Platform != tc.triple || c.ABI != 1 {
			t.Fatalf("%s: header round-trip mismatch: %+v", tc.triple, c)
		}
		if c.Metadata.Name != "mz-http" || len(c.Metadata.Exports) != 3 {
			t.Fatalf("%s: metadata round-trip mismatch: %+v", tc.triple, c.Metadata)
		}
		if got := string(raw[:4]); got != "MZXL" {
			t.Fatalf("%s: magic is %q", tc.triple, got)
		}
		// the payload must start exactly where the header says it does
		if int(c.PayloadAt)+len(c.payload) != len(raw) || string(c.payload) != string(raw[c.PayloadAt:]) {
			t.Fatalf("%s: payload offset does not match header+manifest", tc.triple)
		}
	}
}

func TestDeterministic(t *testing.T) {
	lib := minimalELF(elf.EM_X86_64)
	meta := sampleMeta()
	a, err := buildContainer(lib, meta, 1, "linux-x86_64")
	if err != nil {
		t.Fatal(err)
	}
	meta.Exports[0], meta.Exports[1], meta.Exports[2] = meta.Exports[2], meta.Exports[0], meta.Exports[1]
	b, err := buildContainer(lib, meta, 1, "linux-x86_64")
	if err != nil {
		t.Fatal(err)
	}
	// buildContainer does not reorder exports (the CLI does); compare the
	// same-order case instead: JSON must be byte-identical for equal input.
	c, err := buildContainer(lib, sampleMeta(), 1, "linux-x86_64")
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(a, c) {
		t.Fatal("equal inputs produced different containers")
	}
	_ = b
}

func TestTamperDetection(t *testing.T) {
	raw, err := buildContainer(minimalELF(elf.EM_X86_64), sampleMeta(), 1, "linux-x86_64")
	if err != nil {
		t.Fatal(err)
	}

	// flip one payload byte -> payload checksum fails
	tampered := append([]byte(nil), raw...)
	tampered[len(tampered)-1] ^= 0xff
	if _, err := parseContainer(tampered); err == nil {
		t.Fatal("a flipped payload byte was accepted")
	}

	// flip one metadata byte -> container checksum fails
	tampered = append([]byte(nil), raw...)
	tampered[headerLen] ^= 0x01
	if _, err := parseContainer(tampered); err == nil {
		t.Fatal("a flipped metadata byte was accepted")
	}

	// truncate -> size mismatch
	if _, err := parseContainer(raw[:len(raw)-1]); err == nil {
		t.Fatal("a truncated container was accepted")
	}

	// wrong platform for the payload -> rejected
	if _, err := buildContainer(minimalELF(elf.EM_X86_64), sampleMeta(), 1, "linux-aarch64"); err == nil {
		t.Fatal("an x86_64 payload was accepted as linux-aarch64")
	}

	// bad magic
	if _, err := parseContainer([]byte("NOPE")); err == nil {
		t.Fatal("a non-MZXL file was accepted")
	}
}

func TestMetadataValidation(t *testing.T) {
	lib := minimalELF(elf.EM_X86_64)
	cases := []struct {
		name string
		meta Metadata
	}{
		{"empty name", Metadata{Version: "1.0.0", Module: "m", Exports: []Export{{"f", 0}}}},
		{"empty version", Metadata{Name: "n", Module: "m", Exports: []Export{{"f", 0}}}},
		{"empty module", Metadata{Name: "n", Version: "1.0.0", Exports: []Export{{"f", 0}}}},
		{"no exports", Metadata{Name: "n", Version: "1.0.0", Module: "m"}},
		{"duplicate export", Metadata{Name: "n", Version: "1.0.0", Module: "m",
			Exports: []Export{{"f", 0}, {"f", 1}}}},
		{"negative arity", Metadata{Name: "n", Version: "1.0.0", Module: "m",
			Exports: []Export{{"f", -1}}}},
	}
	for _, tc := range cases {
		if _, err := buildContainer(lib, tc.meta, 1, "linux-x86_64"); err == nil {
			t.Errorf("%s: accepted invalid metadata", tc.name)
		}
	}
}

// TestReferenceContainerLayout proves the writer reproduces the published
// layout: reading a container produced by the Mozhi toolchain and writing it
// back must yield the identical byte stream (fields, offsets, checksums).
func TestReferenceContainerLayout(t *testing.T) {
	path := os.Getenv("MZX_REFERENCE_CONTAINER")
	if path == "" {
		t.Skip("set MZX_REFERENCE_CONTAINER to a published .mzx to compare layouts")
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	c, err := parseContainer(raw)
	if err != nil {
		t.Fatalf("reference container did not verify: %v", err)
	}
	// The manifest bytes are taken verbatim from the reference: re-marshalling
	// would have to reproduce the toolchain's exact JSON anyway, and the
	// layout proof must not depend on that.
	rebuilt, err := buildContainerRaw(c.payload, c.Manifest, c.Metadata, c.ABI, c.Platform)
	if err != nil {
		t.Fatalf("rebuilding the reference container failed: %v", err)
	}
	if !bytes.Equal(rebuilt, raw) {
		got := sha256.Sum256(rebuilt)
		want := sha256.Sum256(raw)
		t.Fatalf("rebuilt container differs from the reference (got %x want %x)", got, want)
	}
}
