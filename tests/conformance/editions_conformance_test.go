package conformance_test

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"github.com/omnibuf/omnibuf-go/omnibufproto"
	"github.com/omnibuf/omnibuf-go/wire"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/reflect/protodesc"
	"google.golang.org/protobuf/reflect/protoreflect"
	"google.golang.org/protobuf/types/descriptorpb"
	"google.golang.org/protobuf/types/dynamicpb"
)

func TestCrossLanguageEditionsConformance(t *testing.T) {
	rootDir, err := filepath.Abs("../..")
	if err != nil {
		t.Fatal(err)
	}
	protoDir := filepath.Join(rootDir, "proto")
	runtimeDir := filepath.Join(rootDir, "runtime")

	pluginDir := t.TempDir()
	pluginBin := filepath.Join(pluginDir, "protoc-gen-omnibuf-nano")
	buildPlugin := exec.Command("go", "build", "-o", pluginBin, "./cmd/protoc-gen-omnibuf-nano")
	buildPlugin.Dir = rootDir
	if out, err := buildPlugin.CombinedOutput(); err != nil {
		t.Fatalf("build plugin: %v\n%s", err, string(out))
	}

	editions := []struct {
		name         string
		editionDecl  string
		importLine   string
		extraOptions string
		exportKw     string
	}{
		{
			name:        "Edition2023",
			editionDecl: `edition = "2023";`,
			importLine:  `import "omnibuf/nano/v1/options.proto";`,
		},
		{
			name:        "Edition2024",
			editionDecl: `edition = "2024";`,
			importLine:  `import option "omnibuf/nano/v1/options.proto";`,
		},
		{
			name:         "Edition2026",
			editionDecl:  `edition = "2026";`,
			importLine:   `import option "omnibuf/nano/v1/options.proto";`,
			extraOptions: "option features.default_symbol_visibility = STRICT;\n",
			exportKw:     "export ",
		},
	}

	for _, ed := range editions {
		t.Run(ed.name, func(t *testing.T) {
			tmpDir := t.TempDir()
			schemaSrc := fmt.Sprintf(`%s
package omnibuf.edtest;
%s
%s
%senum State {
  STATE_UNSPECIFIED = 0;
  STATE_ACTIVE = 1;
}

%smessage Child {
  int32 id = 1;
  string tag = 2 [(omnibuf.nano.v1.field).max_size = 24];
}

%smessage EditionsMsg {
  int32 exp_i32 = 1;
  uint64 exp_u64 = 2;
  bool exp_bool = 3;
  float exp_f32 = 4;
  double exp_f64 = 5;
  State exp_enum = 6;
  string exp_str = 7 [(omnibuf.nano.v1.field).max_size = 32];
  bytes exp_bytes = 8 [(omnibuf.nano.v1.field).max_size = 16];

  int32 imp_i32 = 9 [features.field_presence = IMPLICIT];
  bool imp_bool = 10 [features.field_presence = IMPLICIT];
  string imp_str = 11 [features.field_presence = IMPLICIT, (omnibuf.nano.v1.field).max_size = 24];

  Child child = 12;
  repeated uint32 rep_packed = 13 [features.repeated_field_encoding = PACKED, (omnibuf.nano.v1.field).max_count = 6];
  repeated uint32 rep_expanded = 14 [features.repeated_field_encoding = EXPANDED, (omnibuf.nano.v1.field).max_count = 6];
  repeated Child rep_children = 15 [(omnibuf.nano.v1.field).max_count = 4];

  map<string, int32> map_si = 16 [(omnibuf.nano.v1.field) = {max_count: 4, max_size: 16}];
  map<string, Child> map_sc = 17 [(omnibuf.nano.v1.field) = {max_count: 4, max_size: 16}];

  oneof pick {
    int32 o_i32 = 18;
    bool o_bool = 19;
    string o_str = 20 [(omnibuf.nano.v1.field).max_size = 24];
    Child o_child = 21;
  }
}
`, ed.editionDecl, ed.importLine, ed.extraOptions, ed.exportKw, ed.exportKw, ed.exportKw)

			protoPath := filepath.Join(tmpDir, "ed_conf.proto")
			if err := os.WriteFile(protoPath, []byte(schemaSrc), 0o644); err != nil {
				t.Fatal(err)
			}

			descPath := filepath.Join(tmpDir, "ed_conf.desc.pb")
			protoc := exec.Command("protoc",
				"-I", tmpDir,
				"-I", protoDir,
				"--include_imports",
				"-o", descPath,
				"--plugin=protoc-gen-omnibuf-nano="+pluginBin,
				"--omnibuf-nano_out="+tmpDir,
				protoPath,
			)
			if out, err := protoc.CombinedOutput(); err != nil {
				t.Fatalf("protoc failed: %v\n%s", err, string(out))
			}

			cSrc := `
#include <stdio.h>
#include <stdint.h>
#include "ob_common.h"
#include "ob_decode.h"
#include "ob_encode.h"
#include "ed_conf.ob.h"

int main(void) {
    static uint8_t in_buf[65536];
    static uint8_t out_buf[65536];
    size_t in_len = 0u;
    for (;;) {
        size_t n = fread(in_buf + in_len, 1u, sizeof(in_buf) - in_len, stdin);
        in_len += n;
        if (n == 0u) {
            if (ferror(stdin)) {
                return 2;
            }
            break;
        }
    }

    omnibuf_edtest_EditionsMsg msg = omnibuf_edtest_EditionsMsg_init_zero;
    ob_istream_t is = ob_istream_from_buffer(in_buf, in_len);
    if (!ob_decode(&is, &omnibuf_edtest_EditionsMsg_msg, &msg)) {
        fprintf(stderr, "ob_decode failed: %s\n", is.errmsg ? is.errmsg : "unknown");
        return 1;
    }

    ob_ostream_t os = ob_ostream_from_buffer(out_buf, sizeof(out_buf));
    if (!ob_encode(&os, &omnibuf_edtest_EditionsMsg_msg, &msg)) {
        fprintf(stderr, "ob_encode failed: %s\n", os.errmsg ? os.errmsg : "unknown");
        return 1;
    }

    if (os.bytes_written > 0u) {
        if (fwrite(out_buf, 1u, os.bytes_written, stdout) != os.bytes_written) {
            return 2;
        }
    }
    return 0;
}
`
			cSrcPath := filepath.Join(tmpDir, "ed_roundtrip.c")
			if err := os.WriteFile(cSrcPath, []byte(cSrc), 0o644); err != nil {
				t.Fatal(err)
			}
			cBin := filepath.Join(tmpDir, "ed_roundtrip")
			cc := exec.Command("cc",
				"-Wall", "-Wextra", "-Werror", "-std=c99", "-pedantic",
				"-fsanitize=address,undefined",
				"-I", runtimeDir,
				"-I", tmpDir,
				filepath.Join(runtimeDir, "ob_varint.c"),
				filepath.Join(runtimeDir, "ob_encode.c"),
				filepath.Join(runtimeDir, "ob_decode.c"),
				filepath.Join(tmpDir, "ed_conf.ob.c"),
				cSrcPath,
				"-o", cBin,
			)
			if out, err := cc.CombinedOutput(); err != nil {
				t.Fatalf("cc failed: %v\n%s", err, string(out))
			}

			rawDesc, err := os.ReadFile(descPath)
			if err != nil {
				t.Fatal(err)
			}
			var fds descriptorpb.FileDescriptorSet
			if err := proto.Unmarshal(rawDesc, &fds); err != nil {
				t.Fatal(err)
			}
			files, err := protodesc.NewFiles(&fds)
			if err != nil {
				t.Fatal(err)
			}
			desc, err := files.FindDescriptorByName("omnibuf.edtest.EditionsMsg")
			if err != nil {
				t.Fatal(err)
			}
			md := desc.(protoreflect.MessageDescriptor)
			h := &harness{binPath: cBin, msgDesc: md}

			// Case 1: Absent fields vs explicit zero/false/empty fields.
			t.Run("AbsentVsExplicitZero", func(t *testing.T) {
				absent := dynamicpb.NewMessage(md)
				absentWire, err := (omnibufproto.MarshalOptions{Deterministic: true}).Marshal(absent)
				if err != nil {
					t.Fatal(err)
				}
				cAbsent := h.runCRoundtrip(t, absentWire)
				if len(cAbsent) != 0 {
					t.Fatalf("expected 0 wire bytes for absent message, got %d", len(cAbsent))
				}

				explicitZero := dynamicpb.NewMessage(md)
				fields := md.Fields()
				explicitZero.Set(fields.ByName("exp_i32"), protoreflect.ValueOfInt32(0))
				explicitZero.Set(fields.ByName("exp_u64"), protoreflect.ValueOfUint64(0))
				explicitZero.Set(fields.ByName("exp_bool"), protoreflect.ValueOfBool(false))
				explicitZero.Set(fields.ByName("exp_f32"), protoreflect.ValueOfFloat32(0))
				explicitZero.Set(fields.ByName("exp_f64"), protoreflect.ValueOfFloat64(0))
				explicitZero.Set(fields.ByName("exp_enum"), protoreflect.ValueOfEnum(0))
				explicitZero.Set(fields.ByName("exp_str"), protoreflect.ValueOfString(""))
				explicitZero.Set(fields.ByName("exp_bytes"), protoreflect.ValueOfBytes([]byte{}))
				explicitZero.Set(fields.ByName("o_bool"), protoreflect.ValueOfBool(false))

				zeroWire, err := (omnibufproto.MarshalOptions{Deterministic: true}).Marshal(explicitZero)
				if err != nil {
					t.Fatal(err)
				}
				cZero := h.runCRoundtrip(t, zeroWire)
				if len(cZero) == 0 {
					t.Fatal("expected non-empty wire bytes for explicit zero fields")
				}
				decoded := dynamicpb.NewMessage(md)
				if err := omnibufproto.Unmarshal(cZero, decoded); err != nil {
					t.Fatalf("omnibufproto.Unmarshal failed: %v", err)
				}
				if !proto.Equal(explicitZero, decoded) {
					t.Fatalf("explicit zero mismatch:\norig:    %v\ndecoded: %v", explicitZero, decoded)
				}
			})

			// Case 2: Rich values, unknown open enum, PACKED & EXPANDED, maps, oneof.
			t.Run("RichRoundtrip", func(t *testing.T) {
				orig := dynamicpb.NewMessage(md)
				fields := md.Fields()
				orig.Set(fields.ByName("exp_i32"), protoreflect.ValueOfInt32(-1234))
				orig.Set(fields.ByName("exp_u64"), protoreflect.ValueOfUint64(9999999999))
				orig.Set(fields.ByName("exp_bool"), protoreflect.ValueOfBool(true))
				orig.Set(fields.ByName("exp_f32"), protoreflect.ValueOfFloat32(-3.5))
				orig.Set(fields.ByName("exp_f64"), protoreflect.ValueOfFloat64(2.718281828))
				orig.Set(fields.ByName("exp_enum"), protoreflect.ValueOfEnum(777))
				orig.Set(fields.ByName("exp_str"), protoreflect.ValueOfString("hello-"+ed.name))
				orig.Set(fields.ByName("exp_bytes"), protoreflect.ValueOfBytes([]byte{0xDE, 0xAD, 0xBE, 0xEF}))
				orig.Set(fields.ByName("imp_i32"), protoreflect.ValueOfInt32(88))
				orig.Set(fields.ByName("imp_bool"), protoreflect.ValueOfBool(true))
				orig.Set(fields.ByName("imp_str"), protoreflect.ValueOfString("imp-val"))

				childFD := fields.ByName("child")
				child := dynamicpb.NewMessage(childFD.Message())
				child.Set(childFD.Message().Fields().ByName("id"), protoreflect.ValueOfInt32(0))
				child.Set(childFD.Message().Fields().ByName("tag"), protoreflect.ValueOfString(""))
				orig.Set(childFD, protoreflect.ValueOfMessage(child))

				repP := orig.Mutable(fields.ByName("rep_packed")).List()
				for _, v := range []uint32{0, 42, 65535} {
					repP.Append(protoreflect.ValueOfUint32(v))
				}
				repE := orig.Mutable(fields.ByName("rep_expanded")).List()
				for _, v := range []uint32{1, 2, 3} {
					repE.Append(protoreflect.ValueOfUint32(v))
				}
				repCFD := fields.ByName("rep_children")
				repC := orig.Mutable(repCFD).List()
				c0 := dynamicpb.NewMessage(repCFD.Message())
				c0.Set(repCFD.Message().Fields().ByName("id"), protoreflect.ValueOfInt32(-9))
				c0.Set(repCFD.Message().Fields().ByName("tag"), protoreflect.ValueOfString("rc0"))
				repC.Append(protoreflect.ValueOfMessage(c0))

				mapSI := orig.Mutable(fields.ByName("map_si")).Map()
				mapSI.Set(protoreflect.ValueOfString("a").MapKey(), protoreflect.ValueOfInt32(-1))
				mapSI.Set(protoreflect.ValueOfString("b").MapKey(), protoreflect.ValueOfInt32(0))

				mapSCFD := fields.ByName("map_sc")
				mapSC := orig.Mutable(mapSCFD).Map()
				mv := dynamicpb.NewMessage(mapSCFD.MapValue().Message())
				mv.Set(mapSCFD.MapValue().Message().Fields().ByName("id"), protoreflect.ValueOfInt32(5))
				mv.Set(mapSCFD.MapValue().Message().Fields().ByName("tag"), protoreflect.ValueOfString("mv"))
				mapSC.Set(protoreflect.ValueOfString("k").MapKey(), protoreflect.ValueOfMessage(mv))

				orig.Set(fields.ByName("o_str"), protoreflect.ValueOfString(""))

				goWire, err := (omnibufproto.MarshalOptions{Deterministic: true}).Marshal(orig)
				if err != nil {
					t.Fatal(err)
				}
				cWire := h.runCRoundtrip(t, goWire)
				decoded := dynamicpb.NewMessage(md)
				if err := omnibufproto.Unmarshal(cWire, decoded); err != nil {
					t.Fatalf("omnibufproto.Unmarshal failed: %v", err)
				}
				if !proto.Equal(orig, decoded) {
					t.Fatalf("rich roundtrip mismatch:\norig:    %v\ndecoded: %v", orig, decoded)
				}
			})
		})
	}

	// Verify Edition 2026 DELIMITED submessages (singular & repeated) in C99 produce
	// wire-compatible OB_WIRE_SUBMSG bytes that Go omnibufproto decodes and re-encodes identically.
	t.Run("Edition2026_DelimitedWireCompatWithGo", func(t *testing.T) {
		tmpDir := t.TempDir()
		delimProto := `edition = "2026";
package omnibuf.delim;
import option "omnibuf/nano/v1/options.proto";
option features.default_symbol_visibility = STRICT;

export message Item {
  int32 id = 1;
  string name = 2 [(omnibuf.nano.v1.field).max_size = 24];
}

export message Holder {
  Item single = 1 [features.message_encoding = DELIMITED];
  repeated Item items = 2 [features.message_encoding = DELIMITED, (omnibuf.nano.v1.field).max_count = 4];
}
`
		lpProto := `edition = "2026";
package omnibuf.delim;
import option "omnibuf/nano/v1/options.proto";
option features.default_symbol_visibility = STRICT;

export message Item {
  int32 id = 1;
  string name = 2 [(omnibuf.nano.v1.field).max_size = 24];
}

export message Holder {
  Item single = 1 [features.message_encoding = LENGTH_PREFIXED];
  repeated Item items = 2 [features.message_encoding = LENGTH_PREFIXED, (omnibuf.nano.v1.field).max_count = 4];
}
`
		delimPath := filepath.Join(tmpDir, "delim.proto")
		lpPath := filepath.Join(tmpDir, "lp.proto")
		if err := os.WriteFile(delimPath, []byte(delimProto), 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(lpPath, []byte(lpProto), 0o644); err != nil {
			t.Fatal(err)
		}

		// Generate C99 code for DELIMITED schema.
		protocC := exec.Command("protoc",
			"-I", tmpDir,
			"-I", protoDir,
			"--plugin=protoc-gen-omnibuf-nano="+pluginBin,
			"--omnibuf-nano_out="+tmpDir,
			delimPath,
		)
		if out, err := protocC.CombinedOutput(); err != nil {
			t.Fatalf("protoc C delim failed: %v\n%s", err, string(out))
		}

		// Compile LENGTH_PREFIXED descriptor for Go omnibufproto.
		lpDescPath := filepath.Join(tmpDir, "lp.desc.pb")
		protocLP := exec.Command("protoc",
			"-I", tmpDir,
			"-I", protoDir,
			"--include_imports",
			"-o", lpDescPath,
			lpPath,
		)
		if out, err := protocLP.CombinedOutput(); err != nil {
			t.Fatalf("protoc lp desc failed: %v\n%s", err, string(out))
		}

		cSrc := `
#include <stdio.h>
#include <stdint.h>
#include "ob_common.h"
#include "ob_decode.h"
#include "ob_encode.h"
#include "delim.ob.h"

int main(void) {
    static uint8_t in_buf[4096];
    static uint8_t out_buf[4096];
    size_t in_len = 0u;
    for (;;) {
        size_t n = fread(in_buf + in_len, 1u, sizeof(in_buf) - in_len, stdin);
        in_len += n;
        if (n == 0u) {
            break;
        }
    }
    omnibuf_delim_Holder h = omnibuf_delim_Holder_init_zero;
    ob_istream_t is = ob_istream_from_buffer(in_buf, in_len);
    if (!ob_decode(&is, &omnibuf_delim_Holder_msg, &h)) {
        fprintf(stderr, "ob_decode failed: %s\n", is.errmsg ? is.errmsg : "unknown");
        return 1;
    }
    ob_ostream_t os = ob_ostream_from_buffer(out_buf, sizeof(out_buf));
    if (!ob_encode(&os, &omnibuf_delim_Holder_msg, &h)) {
        fprintf(stderr, "ob_encode failed: %s\n", os.errmsg ? os.errmsg : "unknown");
        return 1;
    }
    if (os.bytes_written > 0u) {
        if (fwrite(out_buf, 1u, os.bytes_written, stdout) != os.bytes_written) {
            return 2;
        }
    }
    return 0;
}
`
		cSrcPath := filepath.Join(tmpDir, "delim_rt.c")
		if err := os.WriteFile(cSrcPath, []byte(cSrc), 0o644); err != nil {
			t.Fatal(err)
		}
		cBin := filepath.Join(tmpDir, "delim_rt")
		cc := exec.Command("cc",
			"-Wall", "-Wextra", "-Werror", "-std=c99", "-pedantic",
			"-fsanitize=address,undefined",
			"-I", runtimeDir,
			"-I", tmpDir,
			filepath.Join(runtimeDir, "ob_varint.c"),
			filepath.Join(runtimeDir, "ob_encode.c"),
			filepath.Join(runtimeDir, "ob_decode.c"),
			filepath.Join(tmpDir, "delim.ob.c"),
			cSrcPath,
			"-o", cBin,
		)
		if out, err := cc.CombinedOutput(); err != nil {
			t.Fatalf("cc delim failed: %v\n%s", err, string(out))
		}

		rawDesc, err := os.ReadFile(lpDescPath)
		if err != nil {
			t.Fatal(err)
		}
		var fds descriptorpb.FileDescriptorSet
		if err := proto.Unmarshal(rawDesc, &fds); err != nil {
			t.Fatal(err)
		}
		files, err := protodesc.NewFiles(&fds)
		if err != nil {
			t.Fatal(err)
		}
		desc, err := files.FindDescriptorByName("omnibuf.delim.Holder")
		if err != nil {
			t.Fatal(err)
		}
		md := desc.(protoreflect.MessageDescriptor)
		orig := dynamicpb.NewMessage(md)

		singleFD := md.Fields().ByName("single")
		single := dynamicpb.NewMessage(singleFD.Message())
		single.Set(singleFD.Message().Fields().ByName("id"), protoreflect.ValueOfInt32(0))
		single.Set(singleFD.Message().Fields().ByName("name"), protoreflect.ValueOfString("delim-one"))
		orig.Set(singleFD, protoreflect.ValueOfMessage(single))

		itemsFD := md.Fields().ByName("items")
		items := orig.Mutable(itemsFD).List()
		for i, nm := range []string{"first", "second"} {
			el := dynamicpb.NewMessage(itemsFD.Message())
			el.Set(itemsFD.Message().Fields().ByName("id"), protoreflect.ValueOfInt32(int32(i+10)))
			el.Set(itemsFD.Message().Fields().ByName("name"), protoreflect.ValueOfString(nm))
			items.Append(protoreflect.ValueOfMessage(el))
		}

		goWire, err := (omnibufproto.MarshalOptions{Deterministic: true}).Marshal(orig)
		if err != nil {
			t.Fatal(err)
		}
		cmd := exec.Command(cBin)
		cmd.Stdin = bytes.NewReader(goWire)
		var stdout, stderr bytes.Buffer
		cmd.Stdout = &stdout
		cmd.Stderr = &stderr
		if err := cmd.Run(); err != nil {
			t.Fatalf("delim_rt failed: %v\nstderr: %s", err, stderr.String())
		}
		cWire := stdout.Bytes()
		if len(cWire) == 0 || cWire[0] != byte(((1<<4)|wire.WireSubMsg)<<1|1) {
			t.Fatalf("DELIMITED C99 output did not use WireSubMsg tag 0x39: %x", cWire)
		}
		if len(cWire) > len(goWire) {
			t.Fatalf("canonical C99 wire bytes (%dB) unexpectedly larger than Go (%dB):\ngo: %x\nc:  %x",
				len(cWire), len(goWire), goWire, cWire)
		}

		decoded := dynamicpb.NewMessage(md)
		if err := omnibufproto.Unmarshal(cWire, decoded); err != nil {
			t.Fatalf("Go Unmarshal of C DELIMITED wire bytes failed: %v", err)
		}
		if !proto.Equal(orig, decoded) {
			t.Fatalf("DELIMITED roundtrip mismatch:\norig:    %v\ndecoded: %v", orig, decoded)
		}
		goWire2, err := (omnibufproto.MarshalOptions{Deterministic: true}).Marshal(decoded)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(goWire, goWire2) {
			t.Fatalf("re-marshaled Go wire bytes differ:\norig: %x\nrt:   %x", goWire, goWire2)
		}
	})

	// Verify Editions CLOSED enums (including non-zero first enumerator and unknown negative values)
	// and non-zero [default = ...] values round-trip byte-for-byte on the OmniBuf wire format.
	t.Run("Editions_ClosedEnumsAndNonZeroDefaults_WireRoundtrip", func(t *testing.T) {
		tmpDir := t.TempDir()
		schemaSrc := `edition = "2024";
package omnibuf.eddef;
import option "omnibuf/nano/v1/options.proto";

export enum ClosedStatus {
  option features.enum_type = CLOSED;
  CLOSED_STATUS_START = 5;
  CLOSED_STATUS_ALT = 9;
  CLOSED_STATUS_ZERO = 0;
}

export enum ClosedMapVal {
  option features.enum_type = CLOSED;
  CLOSED_MAP_ZERO = 0;
  CLOSED_MAP_ONE = 1;
}

export message DefaultsMsg {
  int32 def_i32 = 1 [default = -42];
  bool def_bool = 2 [default = true];
  float def_neg0 = 3 [default = -0.0];
  double def_inf = 4 [default = inf];
  string def_str = 5 [default = "hello\n\"world\"", (omnibuf.nano.v1.field).max_size = 32];
  bytes def_bytes = 6 [default = "\x00\x01\xff", (omnibuf.nano.v1.field).max_size = 16];
  ClosedStatus def_closed = 7;
  repeated ClosedStatus rep_closed = 8 [(omnibuf.nano.v1.field).max_count = 4];
  map<string, ClosedMapVal> map_closed = 9 [(omnibuf.nano.v1.field) = {max_count: 4, max_size: 16}];
}
`
		protoPath := filepath.Join(tmpDir, "ed_def.proto")
		if err := os.WriteFile(protoPath, []byte(schemaSrc), 0o644); err != nil {
			t.Fatal(err)
		}

		protoc := exec.Command("protoc",
			"-I", tmpDir,
			"-I", protoDir,
			"--plugin=protoc-gen-omnibuf-nano="+pluginBin,
			"--omnibuf-nano_out="+tmpDir,
			protoPath,
		)
		if out, err := protoc.CombinedOutput(); err != nil {
			t.Fatalf("protoc ed_def failed: %v\n%s", err, string(out))
		}

		cSrc := `
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ob_common.h"
#include "ob_decode.h"
#include "ob_encode.h"
#include "ed_def.ob.h"

typedef struct {
    uint8_t *buf;
    size_t pos;
    size_t cap;
} out_state_t;

static bool write_cb(ob_ostream_t *stream, const uint8_t *buf, size_t count) {
    out_state_t *st = (out_state_t *)stream->state;
    if (count > st->cap - st->pos) {
        return false;
    }
    memcpy(st->buf + st->pos, buf, count);
    st->pos += count;
    return true;
}

int main(void) {
    static uint8_t in_buf[8192];
    static uint8_t out_buf[8192];
    size_t in_len = 0u;
    for (;;) {
        size_t n = fread(in_buf + in_len, 1u, sizeof(in_buf) - in_len, stdin);
        in_len += n;
        if (n == 0u) {
            break;
        }
    }
    omnibuf_eddef_DefaultsMsg msg = omnibuf_eddef_DefaultsMsg_init_default;
    ob_istream_t is = ob_istream_from_buffer(in_buf, in_len);
    if (!ob_decode(&is, &omnibuf_eddef_DefaultsMsg_msg, &msg)) {
        fprintf(stderr, "ob_decode failed: %s\n", is.errmsg ? is.errmsg : "unknown");
        return 1;
    }
    out_state_t st = {out_buf, 0u, sizeof(out_buf)};
    ob_ostream_t os = {write_cb, &st, sizeof(out_buf), 0u, NULL};
    if (!ob_encode(&os, &omnibuf_eddef_DefaultsMsg_msg, &msg)) {
        fprintf(stderr, "ob_encode failed: %s\n", os.errmsg ? os.errmsg : "unknown");
        return 1;
    }
    if (os.bytes_written > 0u) {
        if (fwrite(out_buf, 1u, os.bytes_written, stdout) != os.bytes_written) {
            return 2;
        }
    }
    return 0;
}
`
		cSrcPath := filepath.Join(tmpDir, "ed_def_rt.c")
		if err := os.WriteFile(cSrcPath, []byte(cSrc), 0o644); err != nil {
			t.Fatal(err)
		}
		cBin := filepath.Join(tmpDir, "ed_def_rt")
		cc := exec.Command("cc",
			"-Wall", "-Wextra", "-Werror", "-std=c99", "-pedantic",
			"-Wshadow", "-Wundef", "-Wcast-align", "-Wstrict-aliasing=2", "-Wdouble-promotion",
			"-fsanitize=address,undefined",
			"-I", runtimeDir,
			"-I", tmpDir,
			filepath.Join(runtimeDir, "ob_varint.c"),
			filepath.Join(runtimeDir, "ob_encode.c"),
			filepath.Join(runtimeDir, "ob_decode.c"),
			filepath.Join(tmpDir, "ed_def.ob.c"),
			cSrcPath,
			"-o", cBin,
		)
		if out, err := cc.CombinedOutput(); err != nil {
			t.Fatalf("cc ed_def failed: %v\n%s", err, string(out))
		}

		h := &harness{binPath: cBin}
		tag := func(b []byte, fnum uint32, wt uint8) []byte {
			return wire.AppendVarint(b, (uint64(fnum)<<4)|uint64(wt))
		}

		// 1. Empty message -> 0 bytes (absent non-zero defaults and closed enum first value are not emitted).
		if cEmpty := h.runCRoundtrip(t, nil); len(cEmpty) != 0 {
			t.Fatalf("expected 0 wire bytes for absent defaults, got %d (%x)", len(cEmpty), cEmpty)
		}

		// 2. Explicit zero / +0.0 / false / "" / empty bytes / closed enum 0 round-trip byte-for-byte.
		var zeroWire []byte
		zeroWire = tag(zeroWire, 1, wire.WireSint)
		zeroWire = wire.AppendVarint(zeroWire, wire.EncodeZigZag(0))
		zeroWire = tag(zeroWire, 2, wire.WireBoolFalse)
		zeroWire = tag(zeroWire, 3, wire.WireFloat32)
		zeroWire = binary.LittleEndian.AppendUint32(zeroWire, 0) // +0.0f
		zeroWire = tag(zeroWire, 4, wire.WireFloat64)
		zeroWire = binary.LittleEndian.AppendUint64(zeroWire, 0) // +0.0
		zeroWire = tag(zeroWire, 5, wire.WireString)
		zeroWire = wire.AppendVarint(zeroWire, 0)
		zeroWire = tag(zeroWire, 6, wire.WireBytes)
		zeroWire = wire.AppendVarint(zeroWire, 0)
		zeroWire = tag(zeroWire, 7, wire.WireSint)
		zeroWire = wire.AppendVarint(zeroWire, wire.EncodeZigZag(0))

		cZero := h.runCRoundtrip(t, zeroWire)
		if !bytes.Equal(zeroWire, cZero) {
			t.Fatalf("explicit zero wire mismatch:\nwant: %x\ngot:  %x", zeroWire, cZero)
		}

		// 3. Present fields equal to defaults + -0.0 + inf + unknown negative closed enum values
		// in singular, repeated, and map value round-trip byte-for-byte.
		var eqWire []byte
		eqWire = tag(eqWire, 1, wire.WireSint)
		eqWire = wire.AppendVarint(eqWire, wire.EncodeZigZag(-42))
		eqWire = tag(eqWire, 2, wire.WireBoolTrue)
		eqWire = tag(eqWire, 3, wire.WireFloat32)
		eqWire = binary.LittleEndian.AppendUint32(eqWire, math.Float32bits(float32(math.Copysign(0, -1))))
		eqWire = tag(eqWire, 4, wire.WireFloat64)
		eqWire = binary.LittleEndian.AppendUint64(eqWire, math.Float64bits(math.Inf(1)))
		strVal := "hello\n\"world\""
		eqWire = tag(eqWire, 5, wire.WireString)
		eqWire = wire.AppendVarint(eqWire, uint64(len(strVal)))
		eqWire = append(eqWire, strVal...)
		rawVal := []byte{0x00, 0x01, 0xFF}
		eqWire = tag(eqWire, 6, wire.WireBytes)
		eqWire = wire.AppendVarint(eqWire, uint64(len(rawVal)))
		eqWire = append(eqWire, rawVal...)
		eqWire = tag(eqWire, 7, wire.WireSint)
		eqWire = wire.AppendVarint(eqWire, wire.EncodeZigZag(-77)) // unknown negative closed enum
		// Repeated closed enum WireArray (WireSint) with known + unknown negative values.
		var arrBody []byte
		arrBody = append(arrBody, wire.WireSint)
		arrBody = wire.AppendVarint(arrBody, 2)
		arrBody = wire.AppendVarint(arrBody, wire.EncodeZigZag(5))
		arrBody = wire.AppendVarint(arrBody, wire.EncodeZigZag(-999))
		eqWire = tag(eqWire, 8, wire.WireArray)
		eqWire = wire.AppendVarint(eqWire, uint64(len(arrBody)))
		eqWire = append(eqWire, arrBody...)
		// Map<string, ClosedMapVal> WireMap (WireString -> WireSint) with unknown negative enum value.
		var mapBody []byte
		mapBody = append(mapBody, wire.WireString, wire.WireSint)
		mapBody = wire.AppendVarint(mapBody, 1)
		mapBody = wire.AppendVarint(mapBody, 1)
		mapBody = append(mapBody, 'k')
		mapBody = wire.AppendVarint(mapBody, wire.EncodeZigZag(-123))
		eqWire = tag(eqWire, 9, wire.WireMap)
		eqWire = wire.AppendVarint(eqWire, uint64(len(mapBody)))
		eqWire = append(eqWire, mapBody...)

		cEq := h.runCRoundtrip(t, eqWire)
		if !bytes.Equal(eqWire, cEq) {
			t.Fatalf("equal-to-default & unknown closed enum wire mismatch:\nwant: %x\ngot:  %x", eqWire, cEq)
		}
	})
}
