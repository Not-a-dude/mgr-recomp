// Export the analyzed code map for a separate, hash-checked binary lifter.
//@category Recomp

import java.io.PrintWriter;
import java.util.TreeSet;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.AddressRange;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.symbol.Reference;

public class ExportRecompCatalog extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 3) {
      throw new IllegalArgumentException(
          "Usage: ExportRecompCatalog.java functions.tsv ranges.tsv computed_jumps.tsv");
    }

    int functions = 0;
    int ranges = 0;
    int jumps = 0;
    int unresolved = 0;
    try (PrintWriter functionOut = new PrintWriter(args[0]);
         PrintWriter rangeOut = new PrintWriter(args[1]);
         PrintWriter jumpOut = new PrintWriter(args[2])) {
      functionOut.println("entry\tthunk\tnoreturn\tcallconv\tname");
      rangeOut.println("entry\tstart\tend_exclusive");
      jumpOut.println("source\tfunction_entry\ttargets\tresolved");

      FunctionIterator functionIt = currentProgram.getFunctionManager().getFunctions(true);
      while (functionIt.hasNext() && !monitor.isCancelled()) {
        Function function = functionIt.next();
        long entry = function.getEntryPoint().getOffset();
        functionOut.printf("%08X\t%d\t%d\t%s\t%s%n", entry,
            function.isThunk() ? 1 : 0, function.hasNoReturn() ? 1 : 0,
            function.getCallingConventionName(),
            function.getName(true).replace('\t', ' ').replace('\n', ' '));
        functions++;
        for (AddressRange range : function.getBody().getAddressRanges()) {
          rangeOut.printf("%08X\t%08X\t%08X%n", entry,
              range.getMinAddress().getOffset(),
              range.getMaxAddress().getOffset() + 1);
          ranges++;
        }
      }

      InstructionIterator instructionIt = currentProgram.getListing().getInstructions(true);
      while (instructionIt.hasNext() && !monitor.isCancelled()) {
        Instruction instruction = instructionIt.next();
        if (!instruction.getFlowType().isJump() ||
            !instruction.getFlowType().isComputed()) {
          continue;
        }
        TreeSet<Long> targets = new TreeSet<>();
        for (Reference reference : instruction.getReferencesFrom()) {
          if (reference.getReferenceType().isJump() &&
              reference.getToAddress().isMemoryAddress()) {
            targets.add(reference.getToAddress().getOffset());
          }
        }
        Function owner = currentProgram.getFunctionManager()
            .getFunctionContaining(instruction.getAddress());
        StringBuilder targetList = new StringBuilder();
        for (long target : targets) {
          if (targetList.length() != 0) targetList.append(',');
          targetList.append(String.format("%08X", target));
        }
        jumpOut.printf("%08X\t%s\t%s\t%d%n",
            instruction.getAddress().getOffset(),
            owner == null ? "" : String.format("%08X", owner.getEntryPoint().getOffset()),
            targetList, targets.isEmpty() ? 0 : 1);
        jumps++;
        if (targets.isEmpty()) unresolved++;
      }
    }
    println("ExportRecompCatalog: " + functions + " functions, " + ranges +
        " body ranges, " + jumps + " computed jumps (" + unresolved +
        " unresolved)");
  }
}
