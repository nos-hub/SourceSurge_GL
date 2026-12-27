#!/usr/bin/env python3
"""
Adds the 1v1 sound/effect filter to EVERY client event handler in one go.

    python add_event_filters.py cl_dll --dry-run     # show what would change
    python add_event_filters.py cl_dll               # apply

For each definition like

    void EV_FireGlock1( event_args_t *args )
    {

it inserts, as the first statement:

    if ( Duel1v1_MuteEvent( args->entindex ) )
        return;

and adds `#include "hud_duel1v1.h"` after the last #include of the file (the file must already include "hud.h").
"""
import re
import sys
from pathlib import Path

DEF = re.compile(
    r'(?P<head>\bvoid\s+(?:DLLEXPORT\s+|EXPORT\s+)?(?P<name>EV_\w+)\s*'
    r'\(\s*(?:struct\s+)?event_args_(?:s|t)\s*\*\s*(?P<arg>\w+)\s*\)\s*)\{'
)
ALREADY = re.compile(r'\s*if\s*\(\s*Duel1v1_MuteEvent')
INCLUDE_LINE = re.compile(r'^[ \t]*#[ \t]*include[ \t]+[<"].*$', re.M)
HEADER = '#include "hud_duel1v1.h"'


def process(path: Path, apply: bool):
    text = path.read_text(encoding="utf-8", errors="surrogateescape")
    newline = "\r\n" if "\r\n" in text else "\n"
    done, skipped = [], []

    def repl(m):
        name, arg = m.group("name"), m.group("arg")
        if ALREADY.match(text, m.end()):
            skipped.append(name)
            return m.group(0)
        done.append(name)
        guard = (newline + "\tif ( Duel1v1_MuteEvent( %s->entindex ) )" % arg +
                 newline + "\t\treturn;" + newline)
        return m.group("head") + "{" + guard

    out = DEF.sub(repl, text)
    warn = None

    if done and HEADER not in out:
        incs = list(INCLUDE_LINE.finditer(out))
        if not incs:
            warn = "no #include found, add %s by hand" % HEADER
        else:
            if not any('"hud.h"' in i.group(0) for i in incs):
                warn = 'file does not include "hud.h": include it before hud_duel1v1.h'
            last = incs[-1]
            out = out[: last.end()] + newline + HEADER + out[last.end():]

    if apply and out != text:
        path.write_text(out, encoding="utf-8", errors="surrogateescape")
    return done, skipped, warn


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    dry = "--dry-run" in sys.argv
    root = Path(args[0] if args else "cl_dll")
    if not root.exists():
        sys.exit("folder not found: %s" % root)

    total = 0
    seen = 0
    for path in sorted(list(root.rglob("*.cpp")) + list(root.rglob("*.c"))):
        if path.name.startswith("hud_duel1v1"):
            continue
        done, skipped, warn = process(path, apply=not dry)
        if not done and not skipped:
            continue
        total += len(done)
        seen += len(done) + len(skipped)
        print("%s: %d guarded%s%s" % (
            path, len(done),
            (", %d already done" % len(skipped)) if skipped else "",
            ("   WARNING: " + warn) if warn else ""))
        for n in done:
            print("    + %s" % n)

    print("\n%s %d event handler(s)." % ("Would guard" if dry else "Guarded", total))
    if total == 0 and seen == 0:
        print("Nothing found. Check the handler signature (void EV_Name( event_args_t *args )) with:")
        print('    grep -rn "event_args" %s | grep -v ";"' % root)


if __name__ == "__main__":
    main()
