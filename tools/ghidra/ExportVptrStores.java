// Find MOV instructions writing a known code-pointer run address to an object.
//@category Recomp

import java.io.PrintWriter;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.HashSet;
import java.util.List;
import java.util.regex.Pattern;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.scalar.Scalar;

public class ExportVptrStores extends GhidraScript {
  private static final Pattern OBJECT_FIELD = Pattern.compile(
      ".*\\[(?:EAX|ECX|EDX|EBX|ESI|EDI)(?: \\+ 0x[0-9a-fA-F]+)?\\]",
      Pattern.CASE_INSENSITIVE);

  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 2) {
      throw new IllegalArgumentException(
          "Usage: ExportVptrStores.java pointer_run_candidates.tsv output.tsv");
    }
    HashSet<Long> tables = new HashSet<>();
    List<String> lines = Files.readAllLines(Path.of(args[0]));
    for (String line : lines.subList(1, lines.size())) {
      tables.add(Long.parseUnsignedLong(line.split("\t")[0], 16));
    }
    int count = 0;
    try (PrintWriter out = new PrintWriter(args[1])) {
      out.println("table_va\tstore_va\tfunction_entry\tdestination");
      FunctionIterator functions = currentProgram.getFunctionManager().getFunctions(true);
      while (functions.hasNext() && !monitor.isCancelled()) {
        Function function = functions.next();
        InstructionIterator instructions = currentProgram.getListing()
            .getInstructions(function.getBody(), true);
        while (instructions.hasNext() && !monitor.isCancelled()) {
          Instruction instruction = instructions.next();
          if (!instruction.getMnemonicString().equals("MOV") ||
              instruction.getNumOperands() < 2) continue;
          String destination = instruction.getDefaultOperandRepresentation(0);
          if (!OBJECT_FIELD.matcher(destination).matches()) continue;
          for (Object operand : instruction.getOpObjects(1)) {
            if (operand instanceof Scalar value &&
                tables.contains(value.getUnsignedValue())) {
              out.printf("%08X\t%08X\t%08X\t%s%n", value.getUnsignedValue(),
                  instruction.getAddress().getOffset(),
                  function.getEntryPoint().getOffset(), destination);
              count++;
            }
          }
        }
      }
    }
    println("ExportVptrStores: " + count + " object-field table stores");
  }
}
