// Command mzxpkg builds, verifies and inspects MZXL/1 library containers —
// the .mzx artifact Mozhi installs as a binary-only package.
//
// It exists so this repository can build and verify its own release artifacts
// with nothing but a Go toolchain, instead of depending on the Mozhi runtime's
// packaging command. mzxpkg implements the documented container contract
// (Mozhi docs: "Binary modules (MZX)"), pinned to a published container.
//
// MZXL/1 layout, little-endian, 160-byte header, verified against a container
// published by the Mozhi toolchain by rebuilding it byte for byte
// (TestReferenceContainerLayout):
//
//	  0   magic "MZXL"           (4 bytes)
//	  4   container version      (u16, 1)
//	  6   module ABI             (u16)
//	  8   header length          (u32, 160)
//	 12   platform triple        (16 bytes, NUL padded: linux-x86_64)
//	 36   container length       (u32, whole file)
//	 44   manifest offset        (u32, 160)
//	 52   manifest length        (u32, bytes of JSON)
//	 56   payload offset         (u32, 160 + manifest length, no padding)
//	 64   payload length         (u32)
//	 72   payload SHA-256        (32 bytes; digest of the payload alone)
//	104   container SHA-256      (32 bytes; digest of the whole file with
//	                              this field left out entirely)
//	136   reserved               (24 bytes, zero)
//	160   manifest JSON, then the payload, no padding
//
// Subcommands:
//
//	mzxpkg build   --lib PATH --meta PATH --platform TRIPLE --out PATH
//	mzxpkg verify  PATH
//	mzxpkg inspect PATH
//	mzxpkg abi     PATH
package main

import (
	"bytes"
	"crypto/sha256"
	"debug/elf"
	"encoding/binary"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"sort"
)

const (
	magic        = "MZXL"
	containerVer = 1
	platformLen  = 16
	// MZXL/1 layout, little-endian, 160-byte header. Every field position
	// below is confirmed by TestReferenceContainerLayout, which rebuilds a
	// container published by the Mozhi toolchain byte for byte.
	//
	//   0   magic "MZXL"             4  container version (u16)
	//   6   module ABI (u16)         8  header length (u32, 160)
	//   12  platform triple (16, NUL padded)
	//   36  container length (u32)
	//   44  manifest offset (u32, 160)
	//   52  manifest length (u32)
	//   56  payload offset (u32)     64  payload length (u32)
	//   72  payload SHA-256 (32)
	//   104 container SHA-256 (32)   136 reserved (24 bytes, zero)
	//   160 manifest JSON, then the payload
	headerLen      = 160
	manifestOff    = 160
	metaNameMax    = 128
	metaVersionMax = 64
	maxContainer   = 64 << 20 // 64 MiB, matching the documented cap
)

// fixed header field offsets
const (
	offVersion      = 4
	offABI          = 6
	offHeaderLen    = 8
	offPlatform     = 12
	offTotal        = 36
	offManifestAt   = 44
	offManifestLen  = 52
	offPayloadAt    = 56
	offPayloadLn    = 64
	offPayloadSum   = 72
	offContainerSum = 104
)

// Metadata is the JSON manifest stored in the container.
type Metadata struct {
	Name    string   `json:"name"`
	Version string   `json:"version"`
	Module  string   `json:"module"`
	Exports []Export `json:"exports"`
}

// Export is one declared function and its minimum arity.
type Export struct {
	Name  string `json:"name"`
	Arity int    `json:"arity"`
}

// Container is a parsed MZXL/1 header plus its manifest.
type Container struct {
	ABI        int
	Platform   string
	Manifest   []byte
	PayloadLen uint64
	PayloadAt  uint64
	Metadata   Metadata
	payload    []byte
}

func verifyMetadata(m Metadata) error {
	if m.Name == "" || len(m.Name) > metaNameMax {
		return fmt.Errorf("metadata name must be 1..%d characters", metaNameMax)
	}
	if m.Version == "" || len(m.Version) > metaVersionMax {
		return fmt.Errorf("metadata version must be 1..%d characters", metaVersionMax)
	}
	if m.Module == "" || len(m.Module) > metaNameMax {
		return fmt.Errorf("metadata module must be 1..%d characters", metaNameMax)
	}
	if len(m.Exports) == 0 {
		return errors.New("metadata must declare at least one export")
	}
	seen := make(map[string]bool, len(m.Exports))
	for _, e := range m.Exports {
		if e.Name == "" {
			return errors.New("an export has an empty name")
		}
		if seen[e.Name] {
			return fmt.Errorf("duplicate export %q", e.Name)
		}
		seen[e.Name] = true
		if e.Arity < 0 {
			return fmt.Errorf("export %q has a negative arity", e.Name)
		}
	}
	return nil
}

// platformCheck rejects a payload whose architecture does not match the
// platform triple recorded in the container.
func platformCheck(triple string, payload []byte) error {
	want := ""
	switch triple {
	case "linux-x86_64":
		want = "EM_X86_64"
	case "linux-aarch64":
		want = "EM_AARCH64"
	default:
		return fmt.Errorf("unsupported platform triple %q (expected linux-x86_64 or linux-aarch64)", triple)
	}
	if len(payload) < 4 || string(payload[:4]) != "\x7fELF" {
		return fmt.Errorf("payload for %s is not an ELF shared library", triple)
	}
	f, err := elf.NewFile(bytes.NewReader(payload))
	if err != nil {
		return fmt.Errorf("payload is not a readable ELF file: %w", err)
	}
	defer f.Close()
	if f.Type != elf.ET_DYN {
		return fmt.Errorf("payload must be a shared library (ELF type ET_DYN), got %s", f.Type)
	}
	if got := f.Machine.String(); got != want {
		return fmt.Errorf("payload machine %s does not match platform %s (%s)", got, triple, want)
	}
	return nil
}

// buildContainer assembles a container. Layout constants and the two
// checksums match the published container byte for byte (see
// TestReferenceContainerLayout).
func buildContainer(lib []byte, meta Metadata, abi int, platform string) ([]byte, error) {
	if err := verifyMetadata(meta); err != nil {
		return nil, err
	}
	if abi < 1 || abi > 255 {
		return nil, fmt.Errorf("abi must be 1..255, got %d", abi)
	}
	if len(platform) == 0 || len(platform) >= platformLen {
		return nil, fmt.Errorf("platform triple must be 1..%d bytes", platformLen-1)
	}
	if err := platformCheck(platform, lib); err != nil {
		return nil, err
	}
	manifest, err := json.Marshal(meta)
	if err != nil {
		return nil, fmt.Errorf("metadata: %w", err)
	}
	return buildContainerRaw(lib, manifest, meta, abi, platform)
}

// buildContainerRaw assembles a container from the manifest bytes exactly as
// given (the layout test uses manifest bytes copied from a published
// container, so it proves field placement independently of JSON encoding).
func buildContainerRaw(lib, manifest []byte, meta Metadata, abi int, platform string) ([]byte, error) {
	total := headerLen + len(manifest) + len(lib)
	if total > maxContainer {
		return nil, fmt.Errorf("container would exceed the %d MiB cap", maxContainer>>20)
	}

	payloadAt := headerLen + len(manifest)
	out := make([]byte, total)
	copy(out[0:], magic)
	binary.LittleEndian.PutUint16(out[offVersion:], containerVer)
	binary.LittleEndian.PutUint16(out[offABI:], uint16(abi))
	copy(out[offPlatform:], platform)
	binary.LittleEndian.PutUint32(out[offHeaderLen:], headerLen)
	binary.LittleEndian.PutUint32(out[offTotal:], uint32(total))
	binary.LittleEndian.PutUint32(out[offManifestAt:], manifestOff)
	binary.LittleEndian.PutUint32(out[offManifestLen:], uint32(len(manifest)))
	binary.LittleEndian.PutUint32(out[offPayloadAt:], uint32(payloadAt))
	binary.LittleEndian.PutUint32(out[offPayloadLn:], uint32(len(lib)))
	copy(out[manifestOff:], manifest)
	copy(out[payloadAt:], lib)

	payloadSum := sha256.Sum256(lib)
	copy(out[offPayloadSum:], payloadSum[:])
	copy(out[offContainerSum:], func() []byte { s := containerDigest(out); return s[:] }())

	if _, err := parseContainer(out); err != nil {
		return nil, fmt.Errorf("self-verification failed: %w", err)
	}
	return out, nil
}

// containerDigest hashes a container without its container-checksum field.
func containerDigest(raw []byte) [32]byte {
	h := sha256.New()
	h.Write(raw[:offContainerSum])
	h.Write(raw[offContainerSum+32:])
	var sum [32]byte
	copy(sum[:], h.Sum(nil))
	return sum
}

// parseContainer validates every structural field, both checksums, the
// manifest and the payload's architecture. The layout is anchored on the
// payload offset (which must place the payload exactly at end-of-file), so a
// container with inconsistent size fields is rejected before anything is
// executed.
func parseContainer(raw []byte) (*Container, error) {
	if len(raw) < headerLen {
		return nil, fmt.Errorf("file is shorter than the %d-byte MZXL header", headerLen)
	}
	if string(raw[0:4]) != magic {
		return nil, errors.New("not an MZXL container (bad magic)")
	}
	if v := binary.LittleEndian.Uint16(raw[offVersion:]); v != containerVer {
		return nil, fmt.Errorf("unsupported MZXL container version %d", v)
	}
	abi := int(binary.LittleEndian.Uint16(raw[offABI:]))

	platform := raw[offPlatform : offPlatform+platformLen]
	if end := bytes.IndexByte(platform, 0); end >= 0 {
		platform = platform[:end]
	}
	headerSize := binary.LittleEndian.Uint32(raw[offHeaderLen:])
	total := binary.LittleEndian.Uint32(raw[offTotal:])
	manifestAt := binary.LittleEndian.Uint32(raw[offManifestAt:])
	manifestLen := binary.LittleEndian.Uint32(raw[offManifestLen:])
	payloadAt := binary.LittleEndian.Uint32(raw[offPayloadAt:])
	payloadLen := binary.LittleEndian.Uint32(raw[offPayloadLn:])

	if total != uint32(len(raw)) {
		return nil, fmt.Errorf("container size %d does not match the header (%d bytes declared)", len(raw), total)
	}
	if len(raw) > maxContainer {
		return nil, fmt.Errorf("container exceeds the %d MiB cap", maxContainer>>20)
	}
	if headerSize != headerLen {
		return nil, fmt.Errorf("header length %d must be %d", headerSize, headerLen)
	}
	if manifestAt != manifestOff {
		return nil, fmt.Errorf("manifest offset %d must be %d", manifestAt, manifestOff)
	}
	if uint64(manifestAt)+uint64(manifestLen) != uint64(payloadAt) {
		return nil, fmt.Errorf("payload offset %d does not follow the %d-byte manifest", payloadAt, manifestLen)
	}
	if payloadAt < manifestOff || payloadAt > uint32(len(raw)) {
		return nil, fmt.Errorf("payload offset %d is outside the container", payloadAt)
	}
	if uint64(payloadAt)+uint64(payloadLen) != uint64(len(raw)) {
		return nil, fmt.Errorf("payload length %d does not match the file size", payloadLen)
	}

	want := containerDigest(raw)
	if got := raw[offContainerSum : offContainerSum+32]; !bytes.Equal(got, want[:]) {
		return nil, fmt.Errorf("container checksum mismatch (header says %x, computed %x)", got, want)
	}
	payloadSum := sha256.Sum256(raw[payloadAt:])
	if got := raw[offPayloadSum : offPayloadSum+32]; !bytes.Equal(got, payloadSum[:]) {
		return nil, fmt.Errorf("payload checksum mismatch (header says %x, computed %x)", got, payloadSum)
	}

	c := &Container{
		ABI:        abi,
		Platform:   string(platform),
		Manifest:   raw[manifestAt:payloadAt],
		PayloadLen: uint64(payloadLen),
		PayloadAt:  uint64(payloadAt),
		payload:    raw[payloadAt:],
	}
	if err := json.Unmarshal(c.Manifest, &c.Metadata); err != nil {
		return nil, fmt.Errorf("manifest JSON: %w", err)
	}
	if err := verifyMetadata(c.Metadata); err != nil {
		return nil, err
	}
	if err := platformCheck(c.Platform, c.payload); err != nil {
		return nil, err
	}
	return c, nil
}

func cmdBuild(args []string) error {
	fs := flag.NewFlagSet("build", flag.ExitOnError)
	lib := fs.String("lib", "", "path to the compiled shared library")
	metaPath := fs.String("meta", "", "path to the metadata JSON")
	platform := fs.String("platform", "", "platform triple (linux-x86_64, linux-aarch64)")
	out := fs.String("out", "", "output .mzx path")
	abi := fs.Int("abi", 1, "module ABI level reported by the container")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if *lib == "" || *metaPath == "" || *platform == "" || *out == "" {
		return errors.New("build requires --lib, --meta, --platform and --out")
	}
	libBytes, err := os.ReadFile(*lib)
	if err != nil {
		return err
	}
	metaBytes, err := os.ReadFile(*metaPath)
	if err != nil {
		return err
	}
	var meta Metadata
	dec := json.NewDecoder(bytes.NewReader(metaBytes))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&meta); err != nil {
		return fmt.Errorf("metadata JSON: %w", err)
	}
	// Exports are stored sorted so equal inputs give equal containers.
	sort.Slice(meta.Exports, func(i, j int) bool { return meta.Exports[i].Name < meta.Exports[j].Name })
	raw, err := buildContainer(libBytes, meta, *abi, *platform)
	if err != nil {
		return err
	}
	if err := os.WriteFile(*out, raw, 0o644); err != nil {
		return err
	}
	sum := sha256.Sum256(raw)
	fmt.Printf("mzxpkg: wrote %s (%s %s, %s, abi %d, %d bytes, sha256 %x)\n",
		*out, meta.Name, meta.Version, *platform, *abi, len(raw), sum)
	return nil
}

func cmdVerify(args []string) error {
	if len(args) != 1 {
		return errors.New("usage: mzxpkg verify PATH")
	}
	raw, err := os.ReadFile(args[0])
	if err != nil {
		return err
	}
	c, err := parseContainer(raw)
	if err != nil {
		return err
	}
	fmt.Printf("verified: %s %s (module %s, abi %d, platform %s, %d exports, %d bytes)\n",
		c.Metadata.Name, c.Metadata.Version, c.Metadata.Module, c.ABI,
		c.Platform, len(c.Metadata.Exports), len(raw))
	return nil
}

func cmdInspect(args []string) error {
	if len(args) != 1 {
		return errors.New("usage: mzxpkg inspect PATH")
	}
	raw, err := os.ReadFile(args[0])
	if err != nil {
		return err
	}
	c, err := parseContainer(raw)
	if err != nil {
		return err
	}
	sum := sha256.Sum256(raw)
	fmt.Printf("name:      %s\n", c.Metadata.Name)
	fmt.Printf("version:   %s\n", c.Metadata.Version)
	fmt.Printf("module:    %s\n", c.Metadata.Module)
	fmt.Printf("abi:       %d\n", c.ABI)
	fmt.Printf("platform:  %s\n", c.Platform)
	fmt.Printf("payload:   %d bytes\n", c.PayloadLen)
	fmt.Printf("sha256:    %x\n", sum)
	fmt.Println("exports:")
	for _, e := range c.Metadata.Exports {
		fmt.Printf("  %-18s arity %d\n", e.Name, e.Arity)
	}
	return nil
}

func cmdABI(args []string) error {
	if len(args) != 1 {
		return errors.New("usage: mzxpkg abi PATH")
	}
	raw, err := os.ReadFile(args[0])
	if err != nil {
		return err
	}
	c, err := parseContainer(raw)
	if err != nil {
		return err
	}
	fmt.Println(c.ABI)
	return nil
}

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: mzxpkg build|verify|inspect|abi ...")
		os.Exit(2)
	}
	var err error
	switch os.Args[1] {
	case "build":
		err = cmdBuild(os.Args[2:])
	case "verify":
		err = cmdVerify(os.Args[2:])
	case "inspect":
		err = cmdInspect(os.Args[2:])
	case "abi":
		err = cmdABI(os.Args[2:])
	default:
		err = fmt.Errorf("unknown subcommand %q", os.Args[1])
	}
	if err != nil {
		fmt.Fprintf(os.Stderr, "mzxpkg: %v\n", err)
		os.Exit(1)
	}
}
