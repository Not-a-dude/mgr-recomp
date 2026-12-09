// Add verified PE switch edges and decode their targets in bounded batches.
//@category Recomp

import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.List;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.RefType;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.SourceType;

public class ApplyVerifiedSwitchTargets extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 3) {
      throw new IllegalArgumentException(
          "Usage: ApplyVerifiedSwitchTargets.java targets.tsv cursor.txt budget");
    }
    List<String> rows = Files.readAllLines(Path.of(args[0]));
    Path cursorPath = Path.of(args[1]);
    int cursor = Files.exists(cursorPath) ?
        Integer.parseInt(Files.readString(cursorPath).trim()) : 1;
    int budget = Integer.parseInt(args[2]);
    if (cursor < 1 || cursor > rows.size() || budget < 1 || budget > 5000) {
      throw new IllegalArgumentException("Invalid cursor or budget");
    }
    int added = 0;
    int decoded = 0;
    int existing = 0;
    int offcut = 0;
    int failed = 0;
    int end = Math.min(cursor + budget, rows.size());
    for (; cursor < end && !monitor.isCancelled(); cursor++) {
      String[] fields = rows.get(cursor).split("\t");
      Address source = toAddr(fields[1]);
      Address target = toAddr(fields[4]);
      Instruction jump = currentProgram.getListing().getInstructionAt(source);
      if (jump == null || !jump.getFlowType().isComputed() ||
          !jump.getFlowType().isJump()) {
        failed++;
        continue;
      }
      var block = currentProgram.getMemory().getBlock(target);
      if (block == null || !block.isExecute()) {
        failed++;
        continue;
      }
      Instruction instruction = currentProgram.getListing().getInstructionAt(target);
      if (instruction == null) {
        if (currentProgram.getListing().getInstructionContaining(target) != null) {
          offcut++;
          continue;
        }
        if (!disassemble(target)) {
          failed++;
          continue;
        }
        decoded++;
      } else {
        existing++;
      }
      boolean hasReference = false;
      for (Reference reference : currentProgram.getReferenceManager().getReferencesFrom(source)) {
        if (reference.getToAddress().equals(target) &&
            reference.getReferenceType().isJump()) {
          hasReference = true;
          break;
        }
      }
      if (!hasReference) {
        currentProgram.getReferenceManager().addMemoryReference(
            source, target, RefType.COMPUTED_JUMP, SourceType.USER_DEFINED, 0);
        added++;
      }
    }
    Path temporary = cursorPath.resolveSibling(cursorPath.getFileName() + ".new");
    Files.writeString(temporary, Integer.toString(cursor) + "\n");
    Files.move(temporary, cursorPath, StandardCopyOption.REPLACE_EXISTING);
    println("ApplyVerifiedSwitchTargets: added=" + added + " decoded=" + decoded +
        " existing=" + existing + " offcut=" + offcut +
        " failed=" + failed + " next_row=" + cursor);
  }
}
