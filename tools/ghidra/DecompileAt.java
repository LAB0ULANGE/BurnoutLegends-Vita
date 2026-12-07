// DecompileAt.java: decompiles the functions at the given addresses (headless).
// args: OUTPUT_FILE ADDRESS...   (hex, e.g. 08842A84). A missing function is created.
// @category PSPRecomp

import ghidra.app.cmd.function.CreateFunctionCmd;
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

import java.io.PrintWriter;

public class DecompileAt extends GhidraScript {
    @Override
    public void run() throws Exception {
        String[] args = getScriptArgs();
        DecompInterface decompiler = new DecompInterface();
        decompiler.openProgram(currentProgram);
        try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
            for (int i = 1; i < args.length; i++) {
                Address address = toAddr(Long.parseLong(args[i], 16));
                Function f = getFunctionAt(address);
                if (f == null) {
                    disassemble(address);
                    new CreateFunctionCmd(address).applyTo(currentProgram);
                    f = getFunctionAt(address);
                }
                if (f == null) {
                    out.println("// " + args[i] + ": no function");
                    continue;
                }
                DecompileResults r = decompiler.decompileFunction(f, 120, monitor);
                out.println("// ================ " + f.getName() + " at " + f.getEntryPoint() + " (" + f.getBody().getNumAddresses() + " bytes)");
                out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// failed: " + r.getErrorMessage());
            }
        }
    }
}
