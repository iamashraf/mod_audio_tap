# SPDX-License-Identifier: MPL-2.0
# Comment ratchet for C files (make lint). Counts the lines that hold comment text, per file. Not counted:
# the licence block that opens a file with SPDX, and lines with a lint tag or tool directive.
# With -v base=FILE: fails if a count differs from the baseline. Without: prints a new baseline.
function flush() {
	if (file != "") { count[file] = n; order[++files] = file }
}
FNR == 1 {
	flush(); file = FILENAME; n = 0; cmt = 0; lic = ($0 ~ /^\/\* SPDX-License-Identifier/)
}
{
	has = cmt; was = lic; i = 1; len = length($0); str = ""
	while (i <= len) {
		c = substr($0, i, 2)
		if (cmt) {
			if (c == "*/") { cmt = 0; i += 2; continue }
		} else if (str != "") {
			if (substr(c, 1, 1) == "\\") { i += 2; continue }
			if (substr(c, 1, 1) == str) { str = "" }
		} else if (c == "/*") {
			cmt = 1; has = 1; i += 2; continue
		} else if (c == "//") {
			has = 1; break
		} else if (substr(c, 1, 1) == "\"" || substr(c, 1, 1) == "'") {
			str = substr(c, 1, 1)
		}
		i++
	}
	exempt = was || /SPDX-License-Identifier|cppcheck-suppress|static ok|wall clock ok|clang-format (off|on)|NOLINT/
	if (has && !exempt) { n++ }
	if (!cmt) { lic = 0 }
}
END {
	flush()
	if (base == "") {
		for (k = 1; k <= files; k++) { print order[k], count[order[k]] }
		exit 0
	}
	while ((getline line < base) > 0) {
		split(line, f, " "); want[f[1]] = f[2] + 0
	}
	bad = 0
	for (k = 1; k <= files; k++) {
		f1 = order[k]; w = (f1 in want) ? want[f1] : 0
		if (count[f1] > w) {
			printf "%s: %d comment lines, baseline %d. Comment only the why the code cannot show: record a decision outside the code, and keep at most a one-line rule where a change could break it.\n", f1, count[f1], w
			bad = 1
		} else if (count[f1] < w) {
			printf "%s: %d comment lines, baseline %d. Lower the baseline: run `make comments-baseline` and commit %s.\n", f1, count[f1], w, base
			bad = 1
		}
		delete want[f1]
	}
	for (f1 in want) {
		printf "%s: in %s but not checked. Lower the baseline: run `make comments-baseline` and commit %s.\n", f1, base, base
		bad = 1
	}
	exit bad
}
