// Admit relocated code-pointer targets only after checking subroutine shape.
//@category Recomp

import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.List;

import ghidra.app.script.GhidraScript;
import ghidra.app.util.PseudoDisassembler;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

public class ValidatePointerCandidates extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 4) {
      throw new IllegalArgumentException(
          "Usage: ValidatePointerCandidates.java ranked.tsv cursor.txt budget decisions.tsv");
    }
    Path rankedPath = Path.of(args[0]);
    Path cursorPath = Path.of(args[1]);
    Path decisionsPath = Path.of(args[3]);
    int budget = Integer.parseInt(args[2]);
    if (budget < 1 || budget > 5000) throw new IllegalArgumentException("budget must be 1..5000");
    List<String> ranked = Files.readAllLines(rankedPath);
    int cursor = Files.exists(cursorPath) ?
        Integer.parseInt(Files.readString(cursorPath).trim()) : 1;
    if (cursor < 1 || cursor > ranked.size()) throw new IllegalArgumentException("invalid cursor");
    PseudoDisassembler pseudo = new PseudoDisassembler(currentProgram);
    int accepted = 0;
    int rejected = 0;
    int existing = 0;
    StringBuilder decisions = new StringBuilder();
    int end = Math.min(cursor + budget, ranked.size());
    for (; cursor < end && !monitor.isCancelled(); cursor++) {
      String[] fields = ranked.get(cursor).split("\t");
      Address address = toAddr(fields[0]);
      String outcome;
      var block = currentProgram.getMemory().getBlock(address);
      if (block == null || !block.isExecute()) {
        outcome = "outside_code";
        rejected++;
      } else if (currentProgram.getFunctionManager().getFunctionAt(address) != null) {
        outcome = "existing";
        existing++;
      } else if (currentProgram.getFunctionManager().getFunctionContaining(address) != null) {
        outcome = "inside_function";
        rejected++;
      } else if (!pseudo.isValidSubroutine(address, true)) {
        outcome = "invalid_subroutine";
        rejected++;
      } else {
        try {
          if (currentProgram.getListing().getInstructionAt(address) == null &&
              !disassemble(address)) {
            outcome = "disassembly_failed";
            rejected++;
          } else {
            Function function = createFunction(address, null);
            outcome = function == null ? "creation_failed" : "accepted";
            if (function == null) rejected++; else accepted++;
          }
        } catch (Exception e) {
          outcome = "creation_failed";
          rejected++;
        }
      }
      decisions.append(fields[0]).append('\t').append(outcome).append('\n');
    }
    if (!Files.exists(decisionsPath)) {
      Files.writeString(decisionsPath, "entry\tdecision\n");
    }
    Files.writeString(decisionsPath, decisions.toString(), StandardOpenOption.APPEND);
    Path temporary = cursorPath.resolveSibling(cursorPath.getFileName() + ".new");
    Files.writeString(temporary, Integer.toString(cursor) + "\n");
    Files.move(temporary, cursorPath, StandardCopyOption.REPLACE_EXISTING);
    println("ValidatePointerCandidates: accepted=" + accepted +
        " existing=" + existing + " rejected=" + rejected +
        " next_row=" + cursor);
  }
}
