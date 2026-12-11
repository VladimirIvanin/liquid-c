#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd)
source_data=${PARSE_CPU_INPUTS:-$root/tmp/bench-warn}
out="${PARSE_CPU_DIR:-$root/tmp/parse-cpu}"
ruby=$(realpath "${PARSE_CPU_RUBY:-$source_data/runtime32/bin/ruby}")
source_data=$(realpath -m "$source_data")
legacy="$source_data/legacy/liquid-c-4.0.0"
scan_src=$(realpath -m "${PARSE_CPU_STRSCAN_SRC:-$root/tmp/ruby-src/ruby-3.4.1/ext/strscan}")
bundle=$(realpath -m "${PARSE_CPU_BIGDECIMAL_GEMS:-$root/tmp/bundle33/ruby/3.3.0}")
flags='-O2 -g -include stdbool.h -Wno-error=incompatible-pointer-types -Wno-error=implicit-function-declaration'
unset RUBYOPT RUBYLIB BUNDLE_GEMFILE DEBUG LIQUID_C_TEST_ALLOC_FAILURES LIQUID_C_CHECKED LIQUID_C_PEDANTIC
mkdir -p "$out/build"
out=$(realpath "$out")
"$ruby" --disable-yjit -e 'abort RUBY_DESCRIPTION unless RUBY_ENGINE == "ruby" && RUBY_VERSION == "3.2.11"'
# Use new labels to preserve existing builds and results.
for item in "$@"; do
  label=${item%%=*}
  ref=${item#*=}
  [[ $label =~ ^[[:alnum:]][[:alnum:]._-]*$ ]]
  dir="$out/build/$label"
  mkdir "$dir"
  (
    cd "$dir"
    case "$item" in
      legacy)
        cp -R "$legacy/lib" .
        cp "$legacy"/ext/liquid_c/*.{rb,c,h} .
        sha256sum "$source_data/legacy/liquid-c-4.0.0.gem" "$source_data/legacy/liquid-4.0.3.gem" > source.txt
        ;;
      strscan)
        cp "$scan_src"/{strscan.c,extconf.rb} .
        cp -R "$scan_src/lib" .
        sha256sum strscan.c extconf.rb lib/strscan/strscan.rb > source.txt
        ;;
      bigdecimal)
        bd_src="$bundle/gems/bigdecimal-4.1.3"
        cp -R "$bd_src/ext/bigdecimal/." .
        cp -R "$bd_src/lib" .
        sha256sum "$bundle/cache/bigdecimal-4.1.3.gem" > source.txt
        ;;
      *=WORKTREE)
        git -C "$root" ls-files -z --cached --others --exclude-standard -- lib ext \
          | while IFS= read -r -d '' path; do
              if [[ -f "$root/$path" ]]; then printf '%s\0' "$path"; fi
            done \
          | tar -C "$root" --null -T - -cf - | tar -xf -
        git -C "$root" rev-parse HEAD > source.txt
        find lib ext -type f -print0 | sort -z | xargs -0 sha256sum >> source.txt
        ;;
      *=*)
        commit=$(git -C "$root" rev-parse --verify "$ref^{commit}")
        git -C "$root" archive "$commit" lib ext | tar -xf -
        printf '%s %s\n' "$commit" "$ref" > source.txt
        ;;
      *) exit 2 ;;
    esac
    extconf=extconf.rb
    if [[ -d ext/liquid_c ]]; then extconf=ext/liquid_c/extconf.rb; fi
    "$ruby" --disable-yjit "$extconf" --with-cflags="$flags"
    make V=1 -j"${JOBS:-4}"
    sha256sum ./*.so
  ) > "$dir/build.log" 2>&1
done
