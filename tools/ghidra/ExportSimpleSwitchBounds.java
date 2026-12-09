// Export simple indexed jump tables guarded by CMP index, limit / JA default.
//@category Recomp

import java.io.PrintWriter;
import java.util.ArrayDeque;
import java.util.Iterator;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.scalar.Scalar;

public class ExportSimpleSwitchBounds extends GhidraScript {
  private static final Pattern TABLE = Pattern.compile(
      "JMP dword ptr \\[([A-Z]+)\\*0x4 \\+ 0x([0-9a-fA-F]+)\\]");

  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 1) {
      throw new IllegalArgumentException("Usage: ExportSimpleSwitchBounds.java output.tsv");
    }
    int count = 0;
    try (PrintWriter out = new PrintWriter(args[0])) {
      out.println("function_entry\tsource\tindex_register\ttable_va\tentries\tcmp_va\tguard_va");
      FunctionIterator functions = currentProgram.getFunctionManager().getFunctions(true);
      while (functions.hasNext() && !monitor.isCancelled()) {
        Function function = functions.next();
        ArrayDeque<Instruction> recent = new ArrayDeque<>();
        InstructionIterator instructions = currentProgram.getListing()
            .getInstructions(function.getBody(), true);
        while (instructions.hasNext() && !monitor.isCancelled()) {
          Instruction instruction = instructions.next();
          Matcher table = TABLE.matcher(instruction.toString());
          if (instruction.getFlowType().isComputed() &&
              instruction.getFlowType().isJump() && table.matches()) {
            Instruction guard = null;
            Instruction compare = null;
            for (Iterator<Instruction> it = recent.descendingIterator(); it.hasNext();) {
              Instruction previous = it.next();
              if (guard == null) {
                if (previous.getMnemonicString().equals("JA")) guard = previous;
                continue;
              }
              if (!previous.getMnemonicString().equals("CMP") ||
                  !previous.getDefaultOperandRepresentation(0)
                      .equalsIgnoreCase(table.group(1))) continue;
              for (Object operand : previous.getOpObjects(1)) {
                if (operand instanceof Scalar limit && limit.getUnsignedValue() < 4096) {
                  compare = previous;
                  out.printf("%08X\t%08X\t%s\t%08X\t%d\t%08X\t%08X%n",
                      function.getEntryPoint().getOffset(),
                      instruction.getAddress().getOffset(), table.group(1),
                      Long.parseUnsignedLong(table.group(2), 16),
                      limit.getUnsignedValue() + 1,
                      compare.getAddress().getOffset(), guard.getAddress().getOffset());
                  count++;
                }
              }
              break;
            }
          }
          recent.addLast(instruction);
          if (recent.size() > 12) recent.removeFirst();
        }
      }
    }
    println("ExportSimpleSwitchBounds: " + count + " candidate tables");
  }
}
