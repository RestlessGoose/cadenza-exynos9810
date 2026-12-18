// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"archive/zip"
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"
)

var variants = map[string]string{
	"N960FXXU9FVG2": "crownlte", "N960NKSU3FTK1": "crownlte-kor",
	"G960FXXUHFVG4": "starlte", "G960NKSU5FVG1": "starlte-kor",
	"G965FXXUHFVG4": "star2lte", "G965NKSU5FVG1": "star2lte-kor",
}

func TestSelection(t *testing.T) {
	const prefix = "androidboot.bootloader="
	const suffix = "\x00Samsung,EXYNOS9810\x00"
	for model, want := range variants {
		board := map[string]string{"N960": "Crown", "G960": "Star", "G965": "Star2"}[model[:4]]
		got, err := identify("foo "+prefix+model+" bar", "Samsung, "+board+" rev26"+suffix)
		if err != nil || got != want {
			t.Fatal(model, got, err)
		}
	}
	cmd := prefix + "G960FXXUHFVG4"
	for _, bad := range []string{"", prefix + "G960F", prefix + "G960UXXUHFVG4", prefix + "G970FXXUHFVG4",
		cmd + " " + prefix + "G960NKSU5FVG1", cmd + " " + cmd, "x" + cmd, prefix + "G965FXXUHFVG4"} {
		if _, err := identify(bad, "Samsung, Star rev26"+suffix); err == nil {
			t.Fatal(bad)
		}
	}
	for _, dt := range []string{"", "Samsung, Star rev26", "Samsung, Star rev26\x00qcom\x00", "Samsung, Star rev26" + suffix + "another"} {
		if _, err := identify(cmd, dt); err == nil {
			t.Fatal(dt)
		}
	}
}

// Simulate recovery losing access to the ZIP during preparation.
type interrupted struct {
	io.ReaderAt
	stop bool
}

func (r *interrupted) ReadAt(p []byte, off int64) (int, error) {
	if r.stop {
		return 0, errors.New("interrupted")
	}
	return r.ReaderAt.ReadAt(p, off)
}

func TestPreparation(t *testing.T) {
	original := manifestHash
	defer func() { manifestHash = original }()
	img := []byte("ANDROID!fixtureSEANDROIDENFORCE")
	size := int64(len(img))
	for _, mode := range []string{"ok", "capacity", "memory", "corrupt", "manifest", "missing", "duplicate", "patch", "interrupted"} {
		t.Run(mode, func(t *testing.T) {
			var buf bytes.Buffer
			w := zip.NewWriter(&buf)
			put := func(name string, b []byte) {
				f, err := w.Create(name)
				if err != nil {
					t.Fatal(err)
				}
				if _, err = f.Write(b); err != nil {
					t.Fatal(err)
				}
			}
			records := map[string]record{reference: {size, digest(img)}}
			if mode == "patch" {
				p := []byte("BSDIFF40broken")
				records["starlte.patch"] = record{int64(len(p)), digest(p)}
				records["starlte.img"] = records[reference]
				put("starlte.patch", p)
			}
			m, err := json.Marshal(records)
			if err != nil {
				t.Fatal(err)
			}
			manifestHash = digest(m)
			if mode == "manifest" {
				manifestHash = digest(img)
			}
			put("manifest.json", m)
			switch mode {
			case "corrupt":
				put(reference, bytes.Repeat([]byte{'x'}, len(img)))
			case "missing":
			case "duplicate":
				put(reference, img)
				put(reference, img)
			default:
				put(reference, img)
			}
			if err := w.Close(); err != nil {
				t.Fatal(err)
			}
			input := &interrupted{bytes.NewReader(buf.Bytes()), false}
			z, err := zip.NewReader(input, int64(buf.Len()))
			if err != nil {
				t.Fatal(err)
			}
			input.stop = mode == "interrupted"
			capacity, ram := size, int64(512<<20)
			if mode == "capacity" {
				capacity--
			}
			if mode == "memory" {
				ram = 0
			}
			target := "crownlte"
			if mode == "patch" {
				target = "starlte"
			}
			got, err := prepare(z, target, capacity, ram)
			if mode != "ok" {
				if err == nil || got != nil {
					t.Fatal("returned writable image on failure")
				}
				return
			}
			if err != nil || !bytes.Equal(got, img) {
				t.Fatal(err)
			}
			f, err := os.CreateTemp(t.TempDir(), "fake-boot")
			if err != nil {
				t.Fatal(err)
			}
			defer f.Close()
			if _, err := bootSize(f); err == nil {
				t.Fatal("accepted regular file as BOOT")
			}
			if _, err := f.WriteAt([]byte("tail"), size); err != nil {
				t.Fatal(err)
			}
			if err := writeImage(f, got); err != nil {
				t.Fatal(err)
			}
			contents, err := os.ReadFile(f.Name())
			if err != nil || string(contents) != string(img)+"tail" {
				t.Fatal("bad write")
			}
		})
	}
}

// The packager runs the recovery decoder on the final archive before publication.
func TestArchive(t *testing.T) {
	path := os.Getenv("CADENZA_TEST_ZIP")
	if path == "" {
		t.Skip("no archive")
	}
	manifestHash = os.Getenv("CADENZA_TEST_SHA256")
	z, err := zip.OpenReader(path)
	if err != nil {
		t.Fatal(err)
	}
	defer z.Close()
	for _, target := range variants {
		t.Run(target, func(t *testing.T) {
			got, err := prepare(&z.Reader, target, limit, 512<<20)
			if err != nil {
				t.Fatal(err)
			}
			want, err := os.ReadFile(filepath.Join(os.Getenv("CADENZA_TEST_IMAGES"), target+".img"))
			if err != nil || !bytes.Equal(got, want) {
				t.Fatal("image mismatch", err)
			}
		})
	}
}
