// Export direct calls and indirect transfers from the current function catalog.
//@category Recomp

import java.io.PrintWriter;
import java.util.TreeSet;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.symbol.Reference;

public class ExportCallEdges extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 2) {
      throw new IllegalArgumentException(
          "Usage: ExportCallEdges.java direct_calls.tsv indirect_flows.tsv");
    }
    int directCount = 0;
    int indirectCount = 0;
    try (PrintWriter direct = new PrintWriter(args[0]);
         PrintWriter indirect = new PrintWriter(args[1])) {
      direct.println("function_entry\tsource\ttarget");
      indirect.println("function_entry\tsource\tkind\ttargets\tresolved");
      FunctionIterator functions = currentProgram.getFunctionManager().getFunctions(true);
      while (functions.hasNext() && !monitor.isCancelled()) {
        Function function = functions.next();
        InstructionIterator instructions = currentProgram.getListing()
            .getInstructions(function.getBody(), true);
        while (instructions.hasNext() && !monitor.isCancelled()) {
          Instruction instruction = instructions.next();
          boolean call = instruction.getFlowType().isCall();
          boolean jump = instruction.getFlowType().isJump();
          if (!call && !jump) continue;
          TreeSet<Long> targets = new TreeSet<>();
          for (Reference reference : instruction.getReferencesFrom()) {
            if (reference.getToAddress().isMemoryAddress() &&
                ((call && reference.getReferenceType().isCall()) ||
                 (jump && reference.getReferenceType().isJump()))) {
              targets.add(reference.getToAddress().getOffset());
            }
          }
          if (instruction.getFlowType().isComputed()) {
            StringBuilder list = new StringBuilder();
            for (long target : targets) {
              if (list.length() > 0) list.append(',');
              list.append(String.format("%08X", target));
            }
            indirect.printf("%08X\t%08X\t%s\t%s\t%d%n",
                function.getEntryPoint().getOffset(),
                instruction.getAddress().getOffset(), call ? "call" : "jump",
                list, targets.isEmpty() ? 0 : 1);
            indirectCount++;
          } else if (call) {
            for (long target : targets) {
              direct.printf("%08X\t%08X\t%08X%n",
                  function.getEntryPoint().getOffset(),
                  instruction.getAddress().getOffset(), target);
              directCount++;
            }
          }
        }
      }
    }
    println("ExportCallEdges: " + directCount + " direct call edges, " +
        indirectCount + " indirect flows");
  }
}
