// Record exact assembly for each unresolved indirect flow site.
//@category Recomp

import java.io.PrintWriter;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;

public class ExportIndirectAssembly extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 1) {
      throw new IllegalArgumentException("Usage: ExportIndirectAssembly.java output.tsv");
    }
    int count = 0;
    try (PrintWriter out = new PrintWriter(args[0])) {
      out.println("function_entry\tsource\tkind\tassembly");
      FunctionIterator functions = currentProgram.getFunctionManager().getFunctions(true);
      while (functions.hasNext() && !monitor.isCancelled()) {
        Function function = functions.next();
        InstructionIterator instructions = currentProgram.getListing()
            .getInstructions(function.getBody(), true);
        while (instructions.hasNext() && !monitor.isCancelled()) {
          Instruction instruction = instructions.next();
          if (!instruction.getFlowType().isComputed() ||
              (!instruction.getFlowType().isCall() &&
               !instruction.getFlowType().isJump())) continue;
          out.printf("%08X\t%08X\t%s\t%s%n",
              function.getEntryPoint().getOffset(),
              instruction.getAddress().getOffset(),
              instruction.getFlowType().isCall() ? "call" : "jump",
              instruction.toString().replace('\t', ' ').replace('\n', ' '));
          count++;
        }
      }
    }
    println("ExportIndirectAssembly: " + count + " indirect sites");
  }
}
