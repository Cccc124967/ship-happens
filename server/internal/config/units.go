package config

import (
	"fmt"
	"math"
	"strconv"
	"strings"
	"time"
)

// Duration decodes a quoted Go duration such as "5m" or "720h".
type Duration struct {
	time.Duration
}

func (duration *Duration) UnmarshalTOML(value any) error {
	text, ok := value.(string)
	if !ok {
		return fmt.Errorf("expected a quoted duration such as %q", "5m")
	}
	parsed, err := time.ParseDuration(text)
	if err != nil {
		return err
	}
	duration.Duration = parsed
	return nil
}

// ByteSize stores a byte count and accepts binary units such as "8GiB".
type ByteSize int64

// ParseByteSize parses a human byte size such as "100GiB" outside of TOML decoding.
func ParseByteSize(text string) (ByteSize, error) {
	var size ByteSize
	if err := size.UnmarshalText([]byte(text)); err != nil {
		return 0, err
	}
	return size, nil
}

func (size *ByteSize) UnmarshalText(text []byte) error {
	value := strings.TrimSpace(string(text))
	number, unit := value, ""
	if index := strings.IndexFunc(value, func(char rune) bool {
		return char < '0' || char > '9'
	}); index >= 0 {
		number, unit = value[:index], strings.TrimSpace(value[index:])
	}

	count, err := strconv.ParseUint(number, 10, 63)
	if err != nil {
		return fmt.Errorf("invalid byte size %q: expected a nonnegative whole number", value)
	}

	var multiplier uint64
	switch unit {
	case "", "B":
		multiplier = 1
	case "KiB":
		multiplier = 1 << 10
	case "MiB":
		multiplier = 1 << 20
	case "GiB":
		multiplier = 1 << 30
	case "TiB":
		multiplier = 1 << 40
	default:
		return fmt.Errorf("invalid byte size %q: expected B, KiB, MiB, GiB or TiB", value)
	}
	if count > math.MaxInt64/multiplier {
		return fmt.Errorf("byte size %q exceeds the signed 64-bit range", value)
	}

	*size = ByteSize(count * multiplier)
	return nil
}
