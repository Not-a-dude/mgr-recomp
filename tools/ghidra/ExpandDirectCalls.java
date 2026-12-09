// Expand a durable work queue through observed direct calls without auto-analysis.
//@category Recomp

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayDeque;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.symbol.Reference;

public class ExpandDirectCalls extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 3) {
      throw new IllegalArgumentException(
          "Usage: ExpandDirectCalls.java pending.txt batch_size stats.tsv");
    }
    Path pendingPath = Path.of(args[0]);
    Path statsPath = Path.of(args[2]);
    int budget = Integer.parseInt(args[1]);
    if (budget < 1 || budget > 5000) {
      throw new IllegalArgumentException("batch_size must be 1..5000");
    }
    LinkedHashSet<Long> pending = new LinkedHashSet<>();
    for (String line : Files.readAllLines(pendingPath)) {
      if (!line.isBlank()) pending.add(Long.parseUnsignedLong(line.trim(), 16));
    }
    ArrayDeque<Long> queue = new ArrayDeque<>(pending);
    HashSet<Long> seen = new HashSet<>(pending);
    int examined = 0;
    int created = 0;
    int existing = 0;
    int rejected = 0;
    int discovered = 0;
    while (!queue.isEmpty() && examined < budget && !monitor.isCancelled()) {
      long va = queue.removeFirst();
      examined++;
      Address address = toAddr(String.format("%08X", va));
      if (!currentProgram.getMemory().contains(address) ||
          !currentProgram.getMemory().getBlock(address).isExecute()) {
        rejected++;
        continue;
      }
      Function function = currentProgram.getFunctionManager().getFunctionAt(address);
      if (function == null) {
        if (currentProgram.getFunctionManager().getFunctionContaining(address) != null) {
          rejected++;
          continue;
        }
        try {
          if (currentProgram.getListing().getInstructionAt(address) == null &&
              !disassemble(address)) {
            rejected++;
            continue;
          }
          function = createFunction(address, null);
        } catch (Exception e) {
          println("ExpandDirectCalls: rejected " + address + ": " + e.getMessage());
          rejected++;
          continue;
        }
        if (function == null) {
          rejected++;
          continue;
        }
        created++;
      } else {
        existing++;
      }

      InstructionIterator instructions = currentProgram.getListing()
          .getInstructions(function.getBody(), true);
      while (instructions.hasNext() && !monitor.isCancelled()) {
        Instruction instruction = instructions.next();
        if (!instruction.getFlowType().isCall() ||
            instruction.getFlowType().isComputed()) continue;
        for (Reference reference : instruction.getReferencesFrom()) {
          if (!reference.getReferenceType().isCall()) continue;
          Address target = reference.getToAddress();
          if (!target.isMemoryAddress()) continue;
          var block = currentProgram.getMemory().getBlock(target);
          if (block == null || !block.isExecute()) continue;
          long targetVa = target.getOffset();
          if (seen.add(targetVa) &&
              currentProgram.getFunctionManager().getFunctionAt(target) == null) {
            queue.addLast(targetVa);
            discovered++;
          }
        }
      }
    }

    Path temporary = pendingPath.resolveSibling(pendingPath.getFileName() + ".new");
    StringBuilder remaining = new StringBuilder();
    for (long va : queue) remaining.append(String.format("%08X%n", va));
    Files.writeString(temporary, remaining.toString());
    try {
      Files.move(temporary, pendingPath, StandardCopyOption.ATOMIC_MOVE,
          StandardCopyOption.REPLACE_EXISTING);
    } catch (IOException e) {
      Files.move(temporary, pendingPath, StandardCopyOption.REPLACE_EXISTING);
    }
    if (!Files.exists(statsPath)) {
      Files.writeString(statsPath,
          "examined\tcreated\texisting\trejected\tdiscovered\tpending\n");
    }
    Files.writeString(statsPath, String.format("%d\t%d\t%d\t%d\t%d\t%d%n",
        examined, created, existing, rejected, discovered, queue.size()),
        java.nio.file.StandardOpenOption.APPEND);
    println("ExpandDirectCalls: examined=" + examined + " created=" + created +
        " existing=" + existing + " rejected=" + rejected +
        " discovered=" + discovered + " pending=" + queue.size());
  }
}
