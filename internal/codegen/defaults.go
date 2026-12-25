package codegen

import (
	"fmt"
	"math"
	"strconv"
	"strings"

	"google.golang.org/protobuf/reflect/protoreflect"
)

// effectiveEnumDefault returns the effective default numeric value for an enum
// field: the explicit [default = ...] value if declared, else the first declared
// enumerator for CLOSED enums (which may be non-zero), else 0.
func effectiveEnumDefault(fd protoreflect.FieldDescriptor) int32 {
	if fd.HasDefault() {
		return int32(fd.Default().Enum())
	}
	if ed := fd.Enum(); ed != nil && ed.IsClosed() && ed.Values().Len() > 0 {
		return int32(ed.Values().Get(0).Number())
	}
	return 0
}

// fieldHasNonZeroDefault reports whether a singular scalar or enum field has a
// non-zero effective default value (including -0.0, inf, -inf, nan, non-empty
// strings/bytes, and non-zero closed-enum first-enumerator defaults).
func fieldHasNonZeroDefault(fd protoreflect.FieldDescriptor) bool {
	if fd.IsList() || fd.IsMap() || isMessageField(fd) {
		return false
	}
	if fd.Kind() == protoreflect.EnumKind {
		return effectiveEnumDefault(fd) != 0
	}
	if !fd.HasDefault() {
		return false
	}
	v := fd.Default()
	switch fd.Kind() {
	case protoreflect.BoolKind:
		return v.Bool()
	case protoreflect.Int32Kind, protoreflect.Sint32Kind, protoreflect.Sfixed32Kind,
		protoreflect.Int64Kind, protoreflect.Sint64Kind, protoreflect.Sfixed64Kind:
		return v.Int() != 0
	case protoreflect.Uint32Kind, protoreflect.Fixed32Kind,
		protoreflect.Uint64Kind, protoreflect.Fixed64Kind:
		return v.Uint() != 0
	case protoreflect.FloatKind:
		return math.Float32bits(float32(v.Float())) != 0
	case protoreflect.DoubleKind:
		return math.Float64bits(v.Float()) != 0
	case protoreflect.StringKind:
		return len(v.String()) > 0
	case protoreflect.BytesKind:
		return len(v.Bytes()) > 0
	default:
		return false
	}
}

// fieldNeedsMathHeader reports whether emitting the default value of fd
// requires <math.h> macros (INFINITY or NAN).
func fieldNeedsMathHeader(fd protoreflect.FieldDescriptor) bool {
	if fd.IsList() || fd.IsMap() || !fd.HasDefault() {
		return false
	}
	switch fd.Kind() {
	case protoreflect.FloatKind:
		f := float64(float32(fd.Default().Float()))
		return math.IsNaN(f) || math.IsInf(f, 0)
	case protoreflect.DoubleKind:
		d := fd.Default().Float()
		return math.IsNaN(d) || math.IsInf(d, 0)
	default:
		return false
	}
}

// messageHasNonZeroDefaults reports whether md (or any non-oneof, non-repeated
// singular submessage field nested within md) has any non-zero default values
// that must be applied on struct initialization / reset / replace-mode decode.
func messageHasNonZeroDefaults(md protoreflect.MessageDescriptor) bool {
	return messageHasNonZeroDefaultsVisited(md, make(map[protoreflect.FullName]bool))
}

func messageHasNonZeroDefaultsVisited(md protoreflect.MessageDescriptor, visited map[protoreflect.FullName]bool) bool {
	if md == nil || md.IsMapEntry() {
		return false
	}
	key := md.FullName()
	if visited[key] {
		return false
	}
	visited[key] = true

	fds := md.Fields()
	for i := 0; i < fds.Len(); i++ {
		f := fds.Get(i)
		if f.IsList() || f.IsMap() {
			continue
		}
		if od := f.ContainingOneof(); od != nil && !od.IsSynthetic() {
			continue
		}
		if isMessageField(f) {
			if messageHasNonZeroDefaultsVisited(f.Message(), visited) {
				return true
			}
			continue
		}
		if fieldHasNonZeroDefault(f) {
			return true
		}
	}
	return false
}

func (g *fileGenerator) needsMathHeader() bool {
	for _, rm := range g.messages {
		if rm.isMap {
			continue
		}
		for _, rf := range rm.fields {
			if fieldNeedsMathHeader(rf.desc) {
				return true
			}
		}
	}
	return false
}

func cEnumConstLiteral(v int32) string {
	if v == math.MinInt32 {
		return "(-2147483647 - 1)"
	}
	return fmt.Sprintf("%d", v)
}

func cInt32Literal(v int32) string {
	if v == math.MinInt32 {
		return "INT32_MIN"
	}
	if v < 0 {
		return fmt.Sprintf("(-INT32_C(%d))", -int64(v))
	}
	return fmt.Sprintf("INT32_C(%d)", v)
}

func cInt64Literal(v int64) string {
	if v == math.MinInt64 {
		return "INT64_MIN"
	}
	if v < 0 {
		return fmt.Sprintf("(-INT64_C(%d))", uint64(-v))
	}
	return fmt.Sprintf("INT64_C(%d)", v)
}

func cUint32Literal(v uint32) string {
	return fmt.Sprintf("UINT32_C(%d)", v)
}

func cUint64Literal(v uint64) string {
	return fmt.Sprintf("UINT64_C(%d)", v)
}

func cFloat32Literal(v float32) string {
	bits := math.Float32bits(v)
	if bits == 0 {
		return "0.0f"
	}
	if bits == 0x80000000 {
		return "-0.0f"
	}
	f64 := float64(v)
	if math.IsNaN(f64) {
		return "NAN"
	}
	if math.IsInf(f64, 1) {
		return "INFINITY"
	}
	if math.IsInf(f64, -1) {
		return "-INFINITY"
	}
	s := strconv.FormatFloat(f64, 'g', -1, 32)
	if !strings.ContainsAny(s, ".eE") {
		s += ".0"
	}
	return s + "f"
}

func cFloat64Literal(v float64) string {
	bits := math.Float64bits(v)
	if bits == 0 {
		return "0.0"
	}
	if bits == 0x8000000000000000 {
		return "-0.0"
	}
	if math.IsNaN(v) {
		return "((double)NAN)"
	}
	if math.IsInf(v, 1) {
		return "((double)INFINITY)"
	}
	if math.IsInf(v, -1) {
		return "(-(double)INFINITY)"
	}
	s := strconv.FormatFloat(v, 'g', -1, 64)
	if !strings.ContainsAny(s, ".eE") {
		s += ".0"
	}
	return s
}

func cStringLiteral(s string) string {
	var b strings.Builder
	b.WriteByte('"')
	for i := 0; i < len(s); i++ {
		c := s[i]
		switch c {
		case '\\':
			b.WriteString(`\\`)
		case '"':
			b.WriteString(`\"`)
		case '?':
			// Escape '?' to prevent accidental C99 trigraph sequences under -pedantic.
			b.WriteString(`\?`)
		case '\a':
			b.WriteString(`\a`)
		case '\b':
			b.WriteString(`\b`)
		case '\f':
			b.WriteString(`\f`)
		case '\n':
			b.WriteString(`\n`)
		case '\r':
			b.WriteString(`\r`)
		case '\t':
			b.WriteString(`\t`)
		case '\v':
			b.WriteString(`\v`)
		default:
			if c >= 0x20 && c <= 0x7e {
				b.WriteByte(c)
			} else {
				fmt.Fprintf(&b, `\%03o`, c)
			}
		}
	}
	b.WriteByte('"')
	return b.String()
}

func cByteArrayElements(data []byte) string {
	var b strings.Builder
	for i, v := range data {
		if i > 0 {
			b.WriteString(", ")
		}
		fmt.Fprintf(&b, "0x%02Xu", v)
	}
	return b.String()
}

func cScalarDefaultExpr(fd protoreflect.FieldDescriptor) string {
	switch fd.Kind() {
	case protoreflect.BoolKind:
		if fd.HasDefault() && fd.Default().Bool() {
			return "true"
		}
		return "false"
	case protoreflect.Int32Kind, protoreflect.Sint32Kind, protoreflect.Sfixed32Kind:
		if fd.HasDefault() {
			return cInt32Literal(int32(fd.Default().Int()))
		}
		return "INT32_C(0)"
	case protoreflect.Int64Kind, protoreflect.Sint64Kind, protoreflect.Sfixed64Kind:
		if fd.HasDefault() {
			return cInt64Literal(fd.Default().Int())
		}
		return "INT64_C(0)"
	case protoreflect.Uint32Kind, protoreflect.Fixed32Kind:
		if fd.HasDefault() {
			return cUint32Literal(uint32(fd.Default().Uint()))
		}
		return "UINT32_C(0)"
	case protoreflect.Uint64Kind, protoreflect.Fixed64Kind:
		if fd.HasDefault() {
			return cUint64Literal(fd.Default().Uint())
		}
		return "UINT64_C(0)"
	case protoreflect.FloatKind:
		if fd.HasDefault() {
			return cFloat32Literal(float32(fd.Default().Float()))
		}
		return "0.0f"
	case protoreflect.DoubleKind:
		if fd.HasDefault() {
			return cFloat64Literal(fd.Default().Float())
		}
		return "0.0"
	case protoreflect.EnumKind:
		return cInt32Literal(effectiveEnumDefault(fd))
	default:
		return "0"
	}
}

func cFieldInitExpr(rf *resolvedField) (string, bool) {
	if rf.oneof != nil || rf.desc.IsList() || rf.desc.IsMap() {
		return "", false
	}
	if isMessageField(rf.desc) {
		if messageHasNonZeroDefaults(rf.desc.Message()) {
			return cTypeName(rf.desc.Message().FullName()) + "_init_default", true
		}
		return "", false
	}
	if !fieldHasNonZeroDefault(rf.desc) {
		return "", false
	}
	switch rf.desc.Kind() {
	case protoreflect.StringKind:
		return cStringLiteral(rf.desc.Default().String()), true
	case protoreflect.BytesKind:
		raw := rf.desc.Default().Bytes()
		if rf.opts.FixedLength {
			return fmt.Sprintf("{ %s }", cByteArrayElements(raw)), true
		}
		return fmt.Sprintf("{ %du, { %s } }", len(raw), cByteArrayElements(raw)), true
	default:
		return cScalarDefaultExpr(rf.desc), true
	}
}
