#!/bin/sh

set -eu

TESTDIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SECILC=${1:-"$TESTDIR/../secilc"}
BASE="$TESTDIR/minimum.cil"
TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

write_chain_module()
{
	dir=$1
	name=$2
	provider=$3
	call=
	if [ -n "$provider" ]; then
		call="  (call $provider.iface (${name}_t))"
	fi

	cat >"$dir/$name.cil" <<EOF
(block $name
  (type ${name}_t)
  (macro iface ((type t))
    (allow t ${name}_t (CLASS (PERM))))
$call
)
EOF
}

check_set()
{
	dir=$1
	shift
	expected=$1
	shift

	"$SECILC" -v -v -o "$dir/policy.bin" "$BASE" "$@" 2>"$dir/log"
	order=$(sed -n 's/^Module load order: //p' "$dir/log")
	if [ "$order" != "$expected" ]; then
		echo "unexpected module order for $dir" >&2
		echo "expected: $expected" >&2
		echo "actual:   $order" >&2
		exit 1
	fi
}

# Set 1: a linear dependency chain, supplied in reverse order.
mkdir "$TMPDIR/chain"
write_chain_module "$TMPDIR/chain" a ""
write_chain_module "$TMPDIR/chain" b a
write_chain_module "$TMPDIR/chain" c b
check_set "$TMPDIR/chain" \
	"$BASE $TMPDIR/chain/a.cil $TMPDIR/chain/b.cil $TMPDIR/chain/c.cil" \
	"$TMPDIR/chain/c.cil" "$TMPDIR/chain/b.cil" "$TMPDIR/chain/a.cil"

# Set 2: a diamond dependency, supplied in mixed order.
mkdir "$TMPDIR/diamond"
write_chain_module "$TMPDIR/diamond" a ""
write_chain_module "$TMPDIR/diamond" b a
write_chain_module "$TMPDIR/diamond" c a
cat >"$TMPDIR/diamond/d.cil" <<'EOF'
(block d
  (type d_t)
  (call b.iface (d_t))
  (call c.iface (d_t))
)
EOF
check_set "$TMPDIR/diamond" \
	"$BASE $TMPDIR/diamond/a.cil $TMPDIR/diamond/c.cil $TMPDIR/diamond/b.cil $TMPDIR/diamond/d.cil" \
	"$TMPDIR/diamond/d.cil" "$TMPDIR/diamond/c.cil" "$TMPDIR/diamond/b.cil" "$TMPDIR/diamond/a.cil"

# Set 3: dependencies expressed with in-statements and block inheritance.
mkdir "$TMPDIR/inherit"
write_chain_module "$TMPDIR/inherit" a ""
cat >"$TMPDIR/inherit/b.cil" <<'EOF'
(in a
  (type b_t)
  (call a.iface (b_t))
)
EOF
cat >"$TMPDIR/inherit/c.cil" <<'EOF'
(block c
  (blockinherit a)
  (type c_t)
  (call a.iface (c_t))
)
EOF
check_set "$TMPDIR/inherit" \
	"$BASE $TMPDIR/inherit/a.cil $TMPDIR/inherit/c.cil $TMPDIR/inherit/b.cil" \
	"$TMPDIR/inherit/c.cil" "$TMPDIR/inherit/b.cil" "$TMPDIR/inherit/a.cil"

# A cycle must fail and name every module on the cycle.
mkdir "$TMPDIR/cycle"
cat >"$TMPDIR/cycle/a.cil" <<'EOF'
(block a
  (macro iface ((type t))
    (call b.iface (t)))
)
EOF
cat >"$TMPDIR/cycle/b.cil" <<'EOF'
(block b
  (macro iface ((type t))
    (call c.iface (t)))
)
EOF
cat >"$TMPDIR/cycle/c.cil" <<'EOF'
(block c
  (macro iface ((type t))
    (call a.iface (t)))
)
EOF
if "$SECILC" -o "$TMPDIR/cycle/policy.bin" "$BASE" \
	"$TMPDIR/cycle/c.cil" "$TMPDIR/cycle/b.cil" "$TMPDIR/cycle/a.cil" \
	>"$TMPDIR/cycle/out" 2>"$TMPDIR/cycle/err"; then
	echo "circular module dependency was accepted" >&2
	exit 1
fi

for module in a b c; do
	if ! grep -q " $module " "$TMPDIR/cycle/err"; then
		echo "cycle diagnostic did not name module $module" >&2
		cat "$TMPDIR/cycle/err" >&2
		exit 1
	fi
done
if ! grep -qi "circular module dependency" "$TMPDIR/cycle/err"; then
	echo "cycle diagnostic was not descriptive" >&2
	cat "$TMPDIR/cycle/err" >&2
	exit 1
fi

echo "module order tests passed"
