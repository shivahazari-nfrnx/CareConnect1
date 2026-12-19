"""Build one board end to end: fan-out, autoroute, DRC, fabrication + assembly outputs."""
import importlib, os, shutil, sys, zipfile, warnings
import drc, gerber, kicad, fabout, render

def build(modname, outroot, passes=60, reroute=True):
    m = importlib.import_module(modname)
    b = m.build()
    probs = b.check_placement()
    if probs:
        raise SystemExit("placement: " + "; ".join(probs))
    failed = b.fanout()
    if failed:
        print("fan-out failed:", failed)
    work = os.path.join(outroot, "work"); os.makedirs(work, exist_ok=True)
    ses = os.path.join(work, b.name + ".ses")
    if reroute or not os.path.exists(ses):
        b.autoroute(work, passes=passes)
    else:
        b.read_ses(ses)
    errors, warns, stats = drc.run(b)
    out = os.path.join(outroot, b.name)
    if os.path.exists(out):
        shutil.rmtree(out)
    fab = os.path.join(out, "gerbers"); asm = os.path.join(out, "assembly"); src = os.path.join(out, "kicad")
    for d in (fab, asm, src, os.path.join(out, "reports")):
        os.makedirs(d)
    res = gerber.write_all(b, fab)
    with zipfile.ZipFile(os.path.join(out, f"{b.name}_Rev0.1_gerbers.zip"), "w", zipfile.ZIP_DEFLATED) as z:
        for fn in sorted(os.listdir(fab)):
            z.write(os.path.join(fab, fn), fn)
    kicad.write(b, os.path.join(src, b.name + ".kicad_pcb"), res["labels"], b.title)
    kicad.write_project(b, os.path.join(src, b.name + ".kicad_pro"))
    shutil.copy(os.path.join(work, b.name + ".dsn"), os.path.join(src, b.name + ".dsn"))
    shutil.copy(ses, os.path.join(src, b.name + ".ses"))
    rows = fabout.bom(b, os.path.join(asm, f"{b.name}_BOM.csv"))
    fabout.cpl(b, os.path.join(asm, f"{b.name}_pick_and_place.csv"))
    fabout.netlist(b, os.path.join(asm, f"{b.name}_netlist.csv"))
    fabout.assembly_pdf(b, os.path.join(asm, f"{b.name}_assembly_top.pdf"), f"{b.name} Rev 0.1 - {b.title}")
    fabout.drc_report(b, os.path.join(out, "reports", f"{b.name}_DRC.txt"), errors, warns, stats, res["skipped"])
    render.draw(b, os.path.join(out, "reports", f"{b.name}_copper_review.png"))
    print(b.name, stats, "errors", len(errors), "warnings", len(warns), "labels skipped", res["skipped"])
    for e in errors[:30]:
        print("  ", e)
    return b, out, errors, stats, res

if __name__ == "__main__":
    build(sys.argv[1], sys.argv[2], reroute=(len(sys.argv) < 4 or sys.argv[3] != "noroute"))
