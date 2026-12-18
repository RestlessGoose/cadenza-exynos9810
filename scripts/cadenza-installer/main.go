// SPDX-License-Identifier: GPL-2.0-only
// Linux ARM64 recovery update-binary. No shell, mounted Android filesystems
// or installed decompression utilities are required.
package main

import (
	"archive/zip"
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"regexp"
	"strconv"
	"strings"
	"syscall"
	"unsafe"
)

const (
	bootPath  = "/dev/block/platform/11120000.ufs/by-name/BOOT"
	reference = "crownlte.img"
	limit     = 64 << 20
)

// Set by the packager. This detects mismatched ZIP contents, not authenticity.
var manifestHash string

type record struct {
	Size   int64
	SHA256 string
}

func identify(cmdline, compatible string) (string, error) {
	var loaders []string
	for _, arg := range strings.Fields(cmdline) {
		if strings.HasPrefix(arg, "androidboot.bootloader=") {
			loaders = append(loaders, strings.TrimPrefix(arg, "androidboot.bootloader="))
		}
	}
	invalid := errors.New("unsupported or ambiguous bootloader / recovery device tree")
	if len(loaders) != 1 || !regexp.MustCompile(`^(G960|G965|N960)[FN][A-Z0-9]{8}$`).MatchString(loaders[0]) {
		return "", invalid
	}
	id := loaders[0]
	board := map[string]string{"G960": "Star", "G965": "Star2", "N960": "Crown"}[id[:4]]
	dt := strings.Split(strings.TrimSuffix(compatible, "\x00"), "\x00")
	if len(dt) != 2 || dt[1] != "Samsung,EXYNOS9810" || !strings.HasPrefix(dt[0], "Samsung, "+board+" rev") {
		return "", invalid
	}
	target := strings.ToLower(board) + "lte"
	if id[4] == 'N' {
		target += "-kor"
	}
	return target, nil
}

func digest(data []byte) string { return fmt.Sprintf("%x", sha256.Sum256(data)) }

func readEntry(z *zip.Reader, name string, want record) ([]byte, error) {
	var entry *zip.File
	for _, f := range z.File {
		if f.Name == name {
			if entry != nil {
				return nil, fmt.Errorf("duplicate %s", name)
			}
			entry = f
		}
	}
	if entry == nil || want.Size <= 0 || want.Size > limit || entry.UncompressedSize64 != uint64(want.Size) {
		return nil, fmt.Errorf("missing or invalid size for %s", name)
	}
	r, err := entry.Open()
	if err != nil {
		return nil, err
	}
	defer r.Close()
	data := make([]byte, want.Size)
	if _, err = io.ReadFull(r, data); err != nil {
		return nil, err
	}
	var tail [1]byte
	if n, end := r.Read(tail[:]); n != 0 || end != io.EOF || digest(data) != want.SHA256 {
		return nil, fmt.Errorf("corrupt %s", name)
	}
	return data, nil
}

func prepare(z *zip.Reader, target string, capacity, available int64) ([]byte, error) {
	var manifest record
	manifest.SHA256 = manifestHash
	for _, f := range z.File {
		if f.Name == "manifest.json" && f.UncompressedSize64 <= 8192 {
			manifest.Size = int64(f.UncompressedSize64)
		}
	}
	data, err := readEntry(z, "manifest.json", manifest)
	if err != nil {
		return nil, err
	}
	var files map[string]record
	if err = json.Unmarshal(data, &files); err != nil {
		return nil, err
	}
	name := target + ".img"
	want := files[name]
	if want.Size <= 0 || want.Size > limit || want.Size > capacity {
		return nil, errors.New("invalid image or insufficient BOOT space")
	}
	patch := target + ".patch"
	delta, patched := files[patch]
	need := want.Size + 32<<20 // runtime and decompression headroom
	if patched {
		need += files[reference].Size + delta.Size
	}
	if available < need {
		return nil, errors.New("insufficient recovery RAM")
	}
	var img []byte
	if patched {
		old, err := readEntry(z, reference, files[reference])
		if err != nil {
			return nil, err
		}
		p, err := readEntry(z, patch, delta)
		if err != nil {
			return nil, err
		}
		img, err = reconstruct(old, p, want.Size)
		if err != nil {
			return nil, err
		}
	} else {
		img, err = readEntry(z, name, want)
		if err != nil {
			return nil, err
		}
	}
	if digest(img) != want.SHA256 || !bytes.HasPrefix(img, []byte("ANDROID!")) || !bytes.HasSuffix(img, []byte("SEANDROIDENFORCE")) {
		return nil, errors.New("reconstructed boot image failed validation")
	}
	return img, nil
}

// Verify the actual opened block device, even when BOOT is a symlink.
func bootSize(f *os.File) (int64, error) {
	var st syscall.Stat_t
	if err := syscall.Fstat(int(f.Fd()), &st); err != nil {
		return 0, err
	}
	if st.Mode&syscall.S_IFMT != syscall.S_IFBLK {
		return 0, errors.New("BOOT is not a block device")
	}
	major := (st.Rdev >> 8) & 0xfff
	minor := (st.Rdev & 255) | ((st.Rdev >> 12) & 0xfff00)
	events, err := os.ReadFile(fmt.Sprintf("/sys/dev/block/%d:%d/uevent", major, minor))
	if err != nil {
		return 0, err
	}
	if !strings.Contains("\n"+string(events)+"\n", "\nPARTNAME=BOOT\n") {
		return 0, errors.New("unexpected partition name")
	}
	var size int64
	const blkgetsize64 = 0x80081272 // ARM64 BLKGETSIZE64
	_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, f.Fd(), blkgetsize64, uintptr(unsafe.Pointer(&size)))
	if errno != 0 {
		return 0, errno
	}
	return size, nil
}

func memory() (int64, error) {
	info, err := os.ReadFile("/proc/meminfo")
	if err != nil {
		return 0, err
	}
	for _, line := range strings.Split(string(info), "\n") {
		var kb int64
		if _, err := fmt.Sscanf(line, "MemAvailable: %d kB", &kb); err == nil {
			return kb * 1024, nil
		}
	}
	return 0, errors.New("cannot determine available RAM")
}

func writeImage(f *os.File, img []byte) error {
	if _, err := f.WriteAt(img, 0); err != nil {
		return err
	}
	if err := f.Sync(); err != nil {
		return err
	}
	hash := sha256.New()
	if _, err := io.CopyN(hash, io.NewSectionReader(f, 0, int64(len(img))), int64(len(img))); err != nil {
		return err
	}
	if fmt.Sprintf("%x", hash.Sum(nil)) != digest(img) {
		return errors.New("BOOT readback mismatch")
	}
	return nil
}

func install(path string, print func(string)) error {
	cmdline, err := os.ReadFile("/proc/cmdline")
	if err != nil {
		return err
	}
	dt, err := os.ReadFile("/proc/device-tree/compatible")
	if err != nil {
		return err
	}
	target, err := identify(string(cmdline), string(dt))
	if err != nil {
		return err
	}
	print("Cadenza " + target + " - replaces the full boot image, including the ramdisk.")
	check, err := os.Open(bootPath)
	if err != nil {
		return err
	}
	size, err := bootSize(check)
	check.Close()
	if err != nil {
		return err
	}
	z, err := zip.OpenReader(path)
	if err != nil {
		return err
	}
	defer z.Close()
	ram, err := memory()
	if err != nil {
		return err
	}
	img, err := prepare(&z.Reader, target, size, ram)
	if err != nil {
		return err
	}

	f, err := os.OpenFile(bootPath, os.O_RDWR|os.O_EXCL, 0)
	if err != nil {
		return err
	}
	defer f.Close()
	capacity, err := bootSize(f)
	if err != nil {
		return err
	}
	if capacity != size {
		return errors.New("BOOT size changed")
	}
	print("SHA256 verified. Writing BOOT - do not interrupt.")
	if err = writeImage(f, img); err != nil {
		return fmt.Errorf("BOOT write or verification failed, restore backup before reboot: %w", err)
	}
	print("BOOT readback verified.")
	return nil
}

func main() {
	if len(os.Args) != 4 {
		os.Exit(1)
	}
	fd, err := strconv.Atoi(os.Args[2])
	if err != nil || fd < 0 {
		os.Exit(1)
	}
	ui := os.NewFile(uintptr(fd), "recovery")
	print := func(text string) { fmt.Fprintf(ui, "ui_print %s\nui_print\n", text) }
	if err = install(os.Args[3], print); err != nil {
		print("Cadenza failed: " + err.Error())
		os.Exit(1)
	}
}
