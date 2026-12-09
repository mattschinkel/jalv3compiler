#!/bin/bash
# Author: Matthew Schinkel, Copyright (c) 2026, all rights reserved.
#
# 32-bit inline assembly (PIC32 / ESP32): encoding pin + diagnostics.
#
# The expected words below are GAS-derived and hand-checked:
#   mips-linux-gnu-as -march=mips32r2 -EL      (block.s, .set nomacro)
#   xtensa-lx106-elf-as --no-transform         (density disabled)
# The div/divu entries are the raw ISA instructions (GAS expands the
# two-operand forms into a divide-by-zero check macro; the macro's inner
# instruction is what this table pins).
#
# Also pins the PARSE-TIME diagnosis contract: a bad mnemonic inside a
# procedure the optimizer drops must still be a compile error (the old
# refusal was raised at code generation, so dead code hid it).
#
# Usage: unit-tests/test_asm_32bit_pin.sh [compiler]
set -u
REPO=$(cd "$(dirname "$0")/.." && pwd)
CC=${1:-$REPO/bin/beta/jalv3-x86-64}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
fails=0
LIBS='demo_lib;third_party/jallib/lib;sims/shared'

compile() {  # compile <file> <asm> <log>
  ( cd "$REPO" && "$CC" -s "$LIBS" -no-codfile -asm "$2" -hex "$WORK/o.hex" \
      "$1" ) > "$3" 2>&1
}

check_words() {  # check_words <asm> <marker1> <marker2> <expected...>
  python3 - "$@" <<'PY'
import re, sys
path, start, end = sys.argv[1], sys.argv[2], sys.argv[3]
exp = [int(x, 16) for x in sys.argv[4:]]
words = []
for line in open(path):
    m = re.match(r'^[0-9a-f]+: ([0-9a-f]{4}) ([0-9a-f]{4})  (.*)$', line)
    if m:
        words.append(((int(m.group(1), 16) << 16) | int(m.group(2), 16),
                      m.group(3).strip()))
idx = [i for i, (w, t) in enumerate(words)
       if t == '.word 0x%08x' % int(start, 16) or
          t == '.word 0x%08x' % int(end, 16)]
if len(idx) != 2 or idx[0] > idx[1]:
    print('      marker pair not found (mips): %r' % (idx,))
    sys.exit(1)
got = [w for w, t in words[idx[0] + 1:idx[1]]]
if got != exp:
    print('      got     :', ' '.join('%08x' % w for w in got))
    print('      expected:', ' '.join('%08x' % w for w in exp))
    sys.exit(1)
print('      %d words match' % len(got))
PY
}

check_esp_words() {  # check_esp_words <asm> <expected...>
  python3 - "$@" <<'PY'
import re, sys
path, exp = sys.argv[1], [int(x, 16) for x in sys.argv[2:]]
ins = []
for line in open(path):
    m = re.match(r'^[0-9a-f]+: ([0-9a-f]{2}) ([0-9a-f]{2}) ([0-9a-f]{2})  (.*)$',
                 line)
    if m:
        w = int(m.group(1), 16) | (int(m.group(2), 16) << 8) \
            | (int(m.group(3), 16) << 16)
        ins.append((w, m.group(4).strip()))
idx = [i for i, (w, t) in enumerate(ins)
       if t in ('movi a7, 0x111', 'movi a7, 0x222')]
if len(idx) != 2 or idx[0] > idx[1]:
    print('      marker pair not found (esp): %r' % (idx,))
    sys.exit(1)
got = [w for w, t in ins[idx[0] + 1:idx[1]]]
if got != exp:
    print('      got     :', ' '.join('%06x' % w for w in got))
    print('      expected:', ' '.join('%06x' % w for w in exp))
    sys.exit(1)
print('      %d words match' % len(got))
PY
}

expect_fail() {  # expect_fail <name> <file> <message>
  local name="$1" file="$2" want="$3" log="$WORK/fail.log"
  compile "$file" "$WORK/fail.asm" "$log"
  if grep -q '^0 errors' "$log"; then
    echo "FAIL: $name compiled clean"; fails=$((fails + 1))
  elif ! grep -qF "$want" "$log"; then
    echo "FAIL: $name (missing '$want')"
    sed 's/^/     /' "$log" | tail -8
    fails=$((fails + 1))
  else
    echo "ok   $name"
  fi
}

# ---------------------------------------------------------------- PIC32
cat > "$WORK/mips.jal" <<'EOF'
include regression_32mx270f256b_device

asm li $t7, 0x111
asm nop
asm sync
asm ehb
asm eret
asm di
asm ei
asm wait
asm lui $t0, 0x1234
asm ori $t0, $t0, 0x5678
asm li $t1, -1
asm move $t2, $t0
asm lui $t3, 0xabcd
asm ori $t3, $t3, 0x1234
asm andi $t3, $t3, 0xff00
asm xori $t3, $t3, 0x00ff
asm addiu $sp, $sp, -8
asm addu $t4, $t0, $t1
asm subu $t4, $t0, $t1
asm and $t4, $t0, $t1
asm or $t4, $t0, $t1
asm xor $t4, $t0, $t1
asm slt $t4, $t0, $t1
asm sltu $t4, $t0, $t1
asm sll $t4, $t0, 4
asm srl $t4, $t0, 4
asm sra $t4, $t0, 4
asm sllv $t4, $t0, $t1
asm srlv $t4, $t0, $t1
asm srav $t4, $t0, $t1
asm mult $t0, $t1
asm multu $t0, $t1
asm div $t0, $t1
asm divu $t0, $t1
asm mfhi $t4
asm mflo $t4
asm mfc0 $t4, 12, 0
asm mtc0 $t4, 12, 0
asm cache 0x10, 0($t0)
asm clz $t4, $t0
asm jr $t0
asm jalr $t0
asm jalr $t2, $t0
asm lw $t4, 16($sp)
asm sw $t4, -4($sp)
asm lb $t4, 0($sp)
asm lbu $t4, 0($sp)
asm lh $t4, 2($sp)
asm lhu $t4, 2($sp)
asm sb $t4, 1($sp)
asm sh $t4, 2($sp)
asm li $t7, 0x222
forever loop
end loop
EOF
if compile "$WORK/mips.jal" "$WORK/mips.asm" "$WORK/mips.log" \
    && grep -q '^0 errors' "$WORK/mips.log"; then
  if check_words "$WORK/mips.asm" 240f0111 240f0222 \
      00000000 0000000f 000000c0 42000018 41606000 41606020 42000020 \
      3c081234 35085678 2409ffff 01005021 3c0babcd 356b1234 316bff00 \
      396b00ff 27bdfff8 01096021 01096023 01096024 01096025 01096026 \
      0109602a 0109602b 00086100 00086102 00086103 01286004 01286006 \
      01286007 01090018 01090019 0109001a 0109001b 00006010 00006012 \
      400c6000 408c6000 bd100000 710c6020 01000008 0100f809 01005009 \
      8fac0010 afacfffc 83ac0000 93ac0000 87ac0002 97ac0002 a3ac0001 \
      a7ac0002; then
    echo "ok   pic32 mnemonic encodings match GAS"
  else
    echo "FAIL: pic32 mnemonic encodings"; fails=$((fails + 1))
  fi
else
  echo "FAIL: pic32 mnemonic block did not compile"
  sed 's/^/     /' "$WORK/mips.log" | tail -10
  fails=$((fails + 1))
fi

# ---------------------------------------------------------------- ESP32
cat > "$WORK/esp.jal" <<'EOF'
include regression_esp32_device

asm movi a7, 0x111
asm nop
asm isync
asm rsync
asm esync
asm dsync
asm memw
asm waiti 0
asm rfe
asm movi a2, 5
asm move a3, a2
asm add a4, a2, a3
asm sub a4, a2, a3
asm and a4, a2, a3
asm or a4, a2, a3
asm xor a4, a2, a3
asm neg a4, a2
asm addi a4, a2, 5
asm ssl a2
asm ssr a2
asm sll a3, a2
asm srl a3, a2
asm sra a3, a2
asm rsr a3, 228
asm wsr a3, 228
asm l32i a3, 0(a2)
asm s32i a3, 4(a2)
asm l8ui a3, 0(a2)
asm l16ui a3, 2(a2)
asm l16si a3, 2(a2)
asm s8i a3, 0(a2)
asm s16i a3, 2(a2)
asm jx a2
asm callx0 a2
asm movi a7, 0x222
forever loop
end loop
EOF
if compile "$WORK/esp.jal" "$WORK/esp.asm" "$WORK/esp.log" \
    && grep -q '^0 errors' "$WORK/esp.log"; then
  if check_esp_words "$WORK/esp.asm" \
      0020f0 002000 002010 002020 002030 0020c0 007000 003000 \
      05a022 203220 804230 c04230 104230 204230 304230 604020 05c242 \
      401200 400200 a13200 913020 b13020 03e430 13e430 \
      002232 016232 000232 011232 019232 004232 015232 0002a0 0002c0; then
    echo "ok   esp32 mnemonic encodings match GAS"
  else
    echo "FAIL: esp32 mnemonic encodings"; fails=$((fails + 1))
  fi
else
  echo "FAIL: esp32 mnemonic block did not compile"
  sed 's/^/     /' "$WORK/esp.log" | tail -10
  fails=$((fails + 1))
fi

# ---------------------------------------------------------------- blocks
# The documented multi-line form is ASSEMBLER ... END ASSEMBLER with no
# `asm` on each line (doc/internal/picjal.txt, assembly.dita).
cat > "$WORK/block.jal" <<'EOF'
include regression_32mx270f256b_device
assembler
   li $t7, 0x111
   nop
   li $t0, 0x12345678
   move $t1, $t0
   sync
   li $t7, 0x222
end assembler
forever loop
end loop
EOF
if compile "$WORK/block.jal" "$WORK/block.asm" "$WORK/block.log" \
    && grep -q '^0 errors' "$WORK/block.log"; then
  if check_words "$WORK/block.asm" 240f0111 240f0222 \
      00000000 3c081234 35085678 01004821 0000000f; then
    echo "ok   pic32 assembler block needs no asm keyword"
  else
    echo "FAIL: pic32 assembler block words"; fails=$((fails + 1))
  fi
else
  echo "FAIL: pic32 assembler block did not compile"
  sed 's/^/     /' "$WORK/block.log" | tail -8
  fails=$((fails + 1))
fi

cat > "$WORK/block_esp.jal" <<'EOF'
include regression_esp32_device
assembler
   movi a7, 0x111
   nop
   movi a2, 5
   add a3, a2, a2
   movi a7, 0x222
end assembler
forever loop
end loop
EOF
if compile "$WORK/block_esp.jal" "$WORK/block_esp.asm" "$WORK/block_esp.log" \
    && grep -q '^0 errors' "$WORK/block_esp.log"; then
  echo "ok   esp32 assembler block needs no asm keyword"
else
  echo "FAIL: esp32 assembler block did not compile"
  sed 's/^/     /' "$WORK/block_esp.log" | tail -8
  fails=$((fails + 1))
fi

cat > "$WORK/block_bad.jal" <<'EOF'
include regression_32mx270f256b_device
assembler
   nop
   frobnicate
end assembler
forever loop
end loop
EOF
expect_fail "pic32 assembler block diagnoses a bad mnemonic" \
  "$WORK/block_bad.jal" "unknown PIC32 assembly mnemonic 'frobnicate'"

# ------------------------------------------------------- PIC32 parity
cat > "$WORK/parity.jal" <<'EOF'
include regression_32mx270f256b_device
var volatile dword a = 0
var volatile bit fbit
asm local table, after_table
assembler
   local lp
   li $t0, 0x12345678
   sw $t0, a
   la $t1, table
   lw $t2, 0($t1)
   sw $t2, a
   goto after_table
table:
   dw 0x0badf00d
   db 0x11, 0x22, 0x33, 0x44
after_table:
   li $t3, 0
lp:
   addiu $t3, $t3, 1
   li $t4, 3
   bne $t3, $t4, lp
   bsf fbit
   btst $t5, fbit
   bcf fbit
end assembler
forever loop
end loop
EOF
if compile "$WORK/parity.jal" "$WORK/parity.asm" "$WORK/parity.log" \
    && grep -q '^0 errors' "$WORK/parity.log" \
    && grep -q 'addiu \$k1, \$gp' "$WORK/parity.asm" \
    && grep -q 'af68 0000' "$WORK/parity.asm" \
    && grep -q '.byte 4 0d f0 ad 0b' "$WORK/parity.asm" \
    && grep -q '.byte 4 11 22 33 44' "$WORK/parity.asm" \
    && grep -q 'bne \$t3, \$t4' "$WORK/parity.asm"; then
  echo "ok   pic32 variables, labels/branches and db/dw"
else
  echo "FAIL: pic32 parity block"
  sed 's/^/     /' "$WORK/parity.log" | tail -10
  fails=$((fails + 1))
fi

cat > "$WORK/db_range.jal" <<'EOF'
include regression_32mx270f256b_device
asm db 256
forever loop
end loop
EOF
expect_fail "pic32 db range is checked" "$WORK/db_range.jal" \
  "out of range -128..255"

cat > "$WORK/ds.jal" <<'EOF'
include regression_32mx270f256b_device
asm ds 0x41, 0x42
forever loop
end loop
EOF
if compile "$WORK/ds.jal" "$WORK/ds.asm" "$WORK/ds.log" \
    && grep -q '^0 errors' "$WORK/ds.log" \
    && grep -q '.byte 4 41 42 00 00' "$WORK/ds.asm"; then
  echo "ok   pic32 ds emits a padded byte run"
else
  echo "FAIL: pic32 ds"
  sed 's/^/     /' "$WORK/ds.log" | tail -8
  fails=$((fails + 1))
fi

# label+offset: LA and a memory operand
cat > "$WORK/lblofs.jal" <<'EOF'
include regression_32mx270f256b_device
asm local table, after
assembler
   la $t0, table+4
   lw $t1, table+4
   goto after
table:
   dw 1
   dw 0x11223344
after:
end assembler
forever loop
end loop
EOF
if compile "$WORK/lblofs.jal" "$WORK/lblofs.asm" "$WORK/lblofs.log" \
    && grep -q '^0 errors' "$WORK/lblofs.log" \
    && grep -q 'addiu \$t0, \$t0, 0x4' "$WORK/lblofs.asm"; then
  echo "ok   pic32 label+offset"
else
  echo "FAIL: pic32 label+offset"
  sed 's/^/     /' "$WORK/lblofs.log" | tail -8
  fails=$((fails + 1))
fi

# a data run larger than the 16-bit node size is split, not refused
python3 - "$WORK/bigdb.jal" <<'PY'
import sys
open(sys.argv[1], "w").write(
    "include regression_32mx270f256b_device\nasm db "
    + ",".join(["1"] * 66000) + "\nforever loop\nend loop\n")
PY
if compile "$WORK/bigdb.jal" "$WORK/bigdb.asm" "$WORK/bigdb.log" \
    && grep -q '^0 errors' "$WORK/bigdb.log"; then
  echo "ok   pic32 db over 64 KB is split"
else
  echo "FAIL: pic32 db over 64 KB"
  sed 's/^/     /' "$WORK/bigdb.log" | tail -8
  fails=$((fails + 1))
fi

# a 16-bit branch offset that does not fit is an error, not a wrapped field
python3 - "$WORK/farbr.jal" <<'PY'
import sys
open(sys.argv[1], "w").write(
    "include regression_32mx270f256b_device\nassembler\n   local far\n"
    "   li $t0, 0\n   li $t1, 1\n   beq $t0, $t1, far\n   nop\n"
    + "   nop\n" * 33000 + "far:\nend assembler\nforever loop\nend loop\n")
PY
expect_fail "pic32 branch range is checked" "$WORK/farbr.jal" \
  "is out of range"

cat > "$WORK/bit_nonbit.jal" <<'EOF'
include regression_32mx270f256b_device
var volatile dword a = 0
asm bsf a
forever loop
end loop
EOF
expect_fail "pic32 bit op needs a bit variable" "$WORK/bit_nonbit.jal" \
  "'bsf' expects a bit variable"

cat > "$WORK/bit_mem.jal" <<'EOF'
include regression_32mx270f256b_device
var volatile bit fbit
asm lw $t0, fbit
forever loop
end loop
EOF
expect_fail "pic32 bit is not a plain memory operand" "$WORK/bit_mem.jal" \
  "bit operands are only supported by bsf/bcf/btst"

cat > "$WORK/esp_store_const.jal" <<'EOF'
include regression_esp32_device
const byte karr[4] = {1, 2, 3, 4}
var volatile byte i = 0
asm s32i a2, karr[i]
forever loop
end loop
EOF
expect_fail "esp32 store to a constant is refused" \
  "$WORK/esp_store_const.jal" "cannot store to the constant"

cat > "$WORK/dw_str.jal" <<'EOF'
include regression_32mx270f256b_device
asm dw "x"
forever loop
end loop
EOF
expect_fail "pic32 dw refuses strings" "$WORK/dw_str.jal" \
  "dw takes numeric constants only"

cat > "$WORK/store_const.jal" <<'EOF'
include regression_32mx270f256b_device
const byte karr[4] = {1, 2, 3, 4}
var volatile byte i = 0
asm sw $t0, karr[i]
forever loop
end loop
EOF
expect_fail "pic32 store to a constant is refused" "$WORK/store_const.jal" \
  "cannot store to the constant"

cat > "$WORK/la_mem.jal" <<'EOF'
include regression_32mx270f256b_device
asm la $t0, 4($sp)
forever loop
end loop
EOF
expect_fail "pic32 la takes an address, not a memory operand" "$WORK/la_mem.jal" \
  "wrong form"

cat > "$WORK/branch_count.jal" <<'EOF'
include regression_32mx270f256b_device
asm bne $t0, $t1
forever loop
end loop
EOF
expect_fail "pic32 branch operand count is checked" "$WORK/branch_count.jal" \
  "'bne' expects 3 operands"

# ---------------------------------------------------------------- goto
cat > "$WORK/goto_mips.jal" <<'EOF'
include regression_32mx270f256b_device
asm goto 0x9d001000
forever loop
end loop
EOF
if compile "$WORK/goto_mips.jal" "$WORK/goto_mips.asm" "$WORK/goto_mips.log" \
    && grep -q '^0 errors' "$WORK/goto_mips.log" \
    && grep -q '3c1a 9d00' "$WORK/goto_mips.asm" \
    && grep -q '375a 1000' "$WORK/goto_mips.asm" \
    && grep -q 'word 0x03400008' "$WORK/goto_mips.asm"; then
  echo "ok   pic32 asm goto (constant address) emits li+jr \$k0"
else
  echo "FAIL: pic32 asm goto"
  sed 's/^/     /' "$WORK/goto_mips.log" | tail -8
  fails=$((fails + 1))
fi

cat > "$WORK/goto_esp.jal" <<'EOF'
include regression_esp32_device
asm goto 0x40081000
forever loop
end loop
EOF
if compile "$WORK/goto_esp.jal" "$WORK/goto_esp.asm" "$WORK/goto_esp.log" \
    && grep -q '^0 errors' "$WORK/goto_esp.log" \
    && grep -q 'jx a2' "$WORK/goto_esp.asm"; then
  echo "ok   esp32 asm goto (constant address) emits jx a2"
else
  echo "FAIL: esp32 asm goto"
  sed 's/^/     /' "$WORK/goto_esp.log" | tail -8
  fails=$((fails + 1))
fi

# ---------------------------------------------------------------- refusals
cat > "$WORK/bad_mnemonic.jal" <<'EOF'
include regression_32mx270f256b_device
asm frobnicate $t0
forever loop
end loop
EOF
expect_fail "pic32 unknown mnemonic is an error" "$WORK/bad_mnemonic.jal" \
  "unknown PIC32 assembly mnemonic 'frobnicate'"

cat > "$WORK/dead_asm.jal" <<'EOF'
include regression_32mx270f256b_device
procedure _never_called is
   asm frobnicate $t0
end procedure
forever loop
end loop
EOF
expect_fail "pic32 bad asm in dead code is still an error" \
  "$WORK/dead_asm.jal" "unknown PIC32 assembly mnemonic 'frobnicate'"

# ESP32 parity: variables, la, labels/branches, label goto, db/dw, bits
if compile "$REPO/sims/esp32/esp32_body_asm_parity.jal" \
    "$WORK/esp_parity.asm" "$WORK/esp_parity.log" \
    && grep -q '^0 errors' "$WORK/esp_parity.log" \
    && grep -q '\.data 4 bytes' "$WORK/esp_parity.asm" \
    && grep -q 'jx a5' "$WORK/esp_parity.asm"; then
  echo "ok   esp32 variables, labels/branches, db/dw and bits"
else
  echo "FAIL: esp32 parity witness"
  sed 's/^/     /' "$WORK/esp_parity.log" | tail -10
  fails=$((fails + 1))
fi

cat > "$WORK/esp_ds.jal" <<'EOF'
include regression_esp32_device
asm ds "AB"
forever loop
end loop
EOF
if compile "$WORK/esp_ds.jal" "$WORK/esp_ds.asm" "$WORK/esp_ds.log" \
    && grep -q '^0 errors' "$WORK/esp_ds.log" \
    && grep -q '\.data 4 bytes' "$WORK/esp_ds.asm"; then
  echo "ok   esp32 ds emits a byte run"
else
  echo "FAIL: esp32 ds"
  sed 's/^/     /' "$WORK/esp_ds.log" | tail -8
  fails=$((fails + 1))
fi

cat > "$WORK/bad_count.jal" <<'EOF'
include regression_32mx270f256b_device
asm addu $t0, $t1
forever loop
end loop
EOF
expect_fail "pic32 operand count is checked" "$WORK/bad_count.jal" \
  "'addu' expects 3 operands"

cat > "$WORK/extra_token.jal" <<'EOF'
include regression_32mx270f256b_device
asm nop 1 2
forever loop
end loop
EOF
expect_fail "pic32 trailing token is refused" "$WORK/extra_token.jal" \
  "unexpected token in asm statement"

cat > "$WORK/bad_imm.jal" <<'EOF'
include regression_32mx270f256b_device
asm sll $t0, $t0, 32
forever loop
end loop
EOF
expect_fail "pic32 immediate range is checked" "$WORK/bad_imm.jal" \
  "out of range"

cat > "$WORK/micromips.jal" <<'EOF'
include regression_32mx270f256b_device
pragma isa micromips
asm nop
forever loop
end loop
EOF
expect_fail "pic32 asm is refused in microMIPS mode" "$WORK/micromips.jal" \
  "not supported with the microMIPS ISA"

cat > "$WORK/bad_esp.jal" <<'EOF'
include regression_esp32_device
asm frobnicate a2
forever loop
end loop
EOF
expect_fail "esp32 unknown mnemonic is an error" "$WORK/bad_esp.jal" \
  "unknown ESP32 assembly mnemonic 'frobnicate'"

cat > "$WORK/bad_esp_off.jal" <<'EOF'
include regression_esp32_device
asm s32i a2, 2(a3)
forever loop
end loop
EOF
expect_fail "esp32 store offset alignment is checked" "$WORK/bad_esp_off.jal" \
  "4-byte multiple"

if [ "$fails" -ne 0 ]; then
  echo "FAILED: $fails check(s)"
  exit 1
fi
echo "PASS"
