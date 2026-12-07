/*
 * FlowRVKanren.h - an RV64GC guest ELF translated ahead of time into microKanren rules, and their evaluator.
 *
 * Translation (translateElf): every basic block of the executable segments becomes one rule in RelEngine's
 * serialized Rule format, so the rule set is store data like any other rule:
 *   head     block(pc)
 *   body     rv(word, pc)            one moded functional op per instruction; FlowRV's own semantics
 *            then one control literal:
 *              fall(target)                       fall through into a split block
 *              jump(word, pc, target)             jal / c.j: link, then the translator's target
 *              branch(word, pc, taken, fallen)    the guard picks one of two successors (a disjunction)
 *              indirect(word, pc)                 jalr / c.jr / c.jalr: dispatch on the computed pc
 *              ecall(word, pc)                    host syscall, or the NETPHYS_TICK suspension
 *              halt(pc)                           an illegal parcel
 * Registers, fcsr and memory are the state threaded through the goals, as memory is in spike 5036. Leaders
 * are the entry, every direct target, the instruction after every control transfer and every function
 * symbol; nothing is discovered at run time, and an indirect jump to a pc without a rule is a fault.
 * Rules are emitted sorted by pc, so the same ELF gives the same bytes.
 *
 * Evaluation (KanrenWorld::runSlice): the functional fragment gives every goal a one-state stream, so bind
 * is sequencing and a successor call is the trampoline. Same contract as FlowRV::runSlice.
 * Self-modifying code is not supported (no FENCE.I flush): the guests do not write their text.
 */
#ifndef FDBSERVER_NETPHYS_FLOWRVKANREN_H
#define FDBSERVER_NETPHYS_FLOWRVKANREN_H
#pragma once

#include "fdbserver/netphys/FlowRV.h"
#include "fdbserver/netphys/RelEngine.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace netphys {
namespace kanren {

// Planted defects for the gate's controls; both live in what the translator owns.
struct TranslateOptions {
	bool swapBranchTargets = false; // every branch rule names its successors the wrong way round
	bool addAsSub = false; // op selection: every ADD becomes SUB
};

enum ControlKind : uint8_t {
	CONTROL_NONE,
	CONTROL_JUMP,
	CONTROL_BRANCH,
	CONTROL_INDIRECT,
	CONTROL_ECALL,
	CONTROL_HALT
};

struct Decoded {
	uint32_t word = 0;
	uint8_t length = 4;
	ControlKind control = CONTROL_NONE;
	uint64_t target = 0; // JUMP / BRANCH
};

inline int64_t signExtend(uint64_t value, int bits) {
	uint64_t sign = 1ULL << (bits - 1);
	return (int64_t)((value ^ sign) - sign);
}

inline Decoded decodeAt(uint32_t parcelLow, uint32_t parcelHigh, uint64_t pc) {
	Decoded decoded;
	if ((parcelLow & 3) != 3) {
		uint32_t c = parcelLow;
		decoded.word = c;
		decoded.length = 2;
		uint32_t quadrant = c & 3, funct3 = (c >> 13) & 7;
		if (c == 0) {
			decoded.control = CONTROL_HALT;
			return decoded;
		}
		switch (quadrant) {
		case 1:
			switch (funct3) {
			case 5: { // C.J
				uint64_t imm = ((c >> 12) & 1) << 11 | ((c >> 11) & 1) << 4 | ((c >> 9) & 3) << 8 |
				               ((c >> 8) & 1) << 10 | ((c >> 7) & 1) << 6 | ((c >> 6) & 1) << 7 | ((c >> 3) & 7) << 1 |
				               ((c >> 2) & 1) << 5;
				decoded.control = CONTROL_JUMP;
				decoded.target = pc + signExtend(imm, 12);
			} break;
			case 6: // C.BEQZ
			case 7: { // C.BNEZ
				uint64_t imm = ((c >> 12) & 1) << 8 | ((c >> 10) & 3) << 3 | ((c >> 5) & 3) << 6 | ((c >> 3) & 3) << 1 |
				               ((c >> 2) & 1) << 5;
				decoded.control = CONTROL_BRANCH;
				decoded.target = pc + signExtend(imm, 9);
			} break;
			}
			break;
		case 2:
			if (funct3 == 4 && ((c >> 2) & 0x1f) == 0) {
				uint32_t rd = (c >> 7) & 0x1f;
				if (rd != 0)
					decoded.control = CONTROL_INDIRECT; // C.JR / C.JALR
				else if ((c >> 12) & 1)
					decoded.control = CONTROL_ECALL; // C.EBREAK: FlowRV hands it to the host like EBREAK
			}
			break;
		}
		return decoded;
	}
	uint32_t ins = parcelLow | (parcelHigh << 16);
	decoded.word = ins;
	switch (ins & 0x7f) {
	case 0x63: {
		uint64_t imm =
		    ((ins >> 31) & 1) << 12 | ((ins >> 7) & 1) << 11 | ((ins >> 25) & 0x3f) << 5 | ((ins >> 8) & 0xf) << 1;
		decoded.control = CONTROL_BRANCH;
		decoded.target = pc + signExtend(imm, 13);
	} break;
	case 0x6f: {
		uint64_t imm =
		    ((ins >> 31) & 1) << 20 | ((ins >> 12) & 0xff) << 12 | ((ins >> 20) & 1) << 11 | ((ins >> 21) & 0x3ff) << 1;
		decoded.control = CONTROL_JUMP;
		decoded.target = pc + signExtend(imm, 21);
	} break;
	case 0x67:
		decoded.control = CONTROL_INDIRECT;
		break;
	case 0x73:
		if (((ins >> 12) & 7) == 0)
			decoded.control = CONTROL_ECALL;
		break;
	}
	return decoded;
}

struct Segment {
	uint64_t address = 0;
	std::vector<uint8_t> bytes;
};

inline uint64_t readLittle(std::vector<uint8_t> const& bytes, size_t offset, int width) {
	uint64_t value = 0;
	for (int i = 0; i < width; i++)
		value |= (uint64_t)bytes[offset + i] << (8 * i);
	return value;
}

// The executable PT_LOAD segments and the function symbols of an ELF64 little-endian image.
inline bool readElf(std::vector<uint8_t> const& elf,
                    std::vector<Segment>& r_segments,
                    std::vector<uint64_t>& r_functions,
                    uint64_t& r_entry) {
	if (elf.size() < 64 || std::memcmp(elf.data(),
	                                   "\x7f"
	                                   "ELF",
	                                   4) != 0)
		return false;
	r_entry = readLittle(elf, 24, 8);
	uint64_t programHeaders = readLittle(elf, 32, 8), sectionHeaders = readLittle(elf, 40, 8);
	uint64_t programEntrySize = readLittle(elf, 54, 2), programCount = readLittle(elf, 56, 2);
	uint64_t sectionEntrySize = readLittle(elf, 58, 2), sectionCount = readLittle(elf, 60, 2);
	for (uint64_t i = 0; i < programCount; i++) {
		size_t header = programHeaders + i * programEntrySize;
		if (readLittle(elf, header, 4) != 1 || !(readLittle(elf, header + 4, 4) & 1)) // PT_LOAD with PF_X
			continue;
		uint64_t offset = readLittle(elf, header + 8, 8), fileSize = readLittle(elf, header + 32, 8);
		Segment segment;
		segment.address = readLittle(elf, header + 16, 8);
		segment.bytes.assign(elf.begin() + offset, elf.begin() + offset + fileSize);
		r_segments.push_back(std::move(segment));
	}
	for (uint64_t i = 0; i < sectionCount; i++) {
		size_t header = sectionHeaders + i * sectionEntrySize;
		if (readLittle(elf, header + 4, 4) != 2) // SHT_SYMTAB
			continue;
		uint64_t offset = readLittle(elf, header + 24, 8), size = readLittle(elf, header + 32, 8);
		for (uint64_t symbol = offset; symbol + 24 <= offset + size; symbol += 24)
			if ((elf[symbol + 4] & 0xf) == 2) // STT_FUNC
				r_functions.push_back(readLittle(elf, symbol + 8, 8));
	}
	return !r_segments.empty();
}

constexpr size_t MAX_BODY_LITERALS = 200; // a rule's body count is a u8; long blocks split with fall()

inline releng::Term constantTerm(uint64_t value, int width) {
	releng::Term term;
	term.constant.resize(width);
	for (int i = 0; i < width; i++)
		term.constant[i] = (char)(value >> (8 * i));
	return term;
}

inline releng::Literal literal(char const* predicate, std::initializer_list<releng::Term> arguments) {
	releng::Literal made;
	made.predicate = predicate;
	made.arguments = arguments;
	return made;
}

inline uint32_t plantAddAsSub(uint32_t word, uint8_t length) {
	if (length == 4 && (word & 0x7f) == 0x33 && ((word >> 12) & 7) == 0 && (word >> 25) == 0)
		return word | (0x20u << 25);
	return word;
}

// The rule set: u32 count, then per rule u32 length + serialized Rule, ordered by block pc.
inline std::string translateElf(std::vector<uint8_t> const& elf, TranslateOptions options = {}) {
	std::vector<Segment> segments;
	std::vector<uint64_t> functions;
	uint64_t entry = 0;
	if (!readElf(elf, segments, functions, entry))
		return {};
	std::set<uint64_t> leaders(functions.begin(), functions.end());
	leaders.insert(entry);
	std::vector<std::pair<uint64_t, Decoded>> instructions; // linear sweep, 2-byte steps over illegal parcels
	for (Segment const& segment : segments) {
		size_t offset = 0;
		while (offset + 2 <= segment.bytes.size()) {
			uint32_t low = (uint32_t)readLittle(segment.bytes, offset, 2);
			uint32_t high = offset + 4 <= segment.bytes.size() ? (uint32_t)readLittle(segment.bytes, offset + 2, 2) : 0;
			uint64_t pc = segment.address + offset;
			Decoded decoded = decodeAt(low, high, pc);
			instructions.push_back({ pc, decoded });
			if (decoded.control != CONTROL_NONE) {
				leaders.insert(pc + decoded.length);
				if (decoded.control == CONTROL_JUMP || decoded.control == CONTROL_BRANCH)
					leaders.insert(decoded.target);
			}
			offset += decoded.length;
		}
	}
	std::vector<std::string> rules;
	size_t index = 0;
	while (index < instructions.size()) {
		uint64_t blockPc = instructions[index].first;
		releng::Rule rule;
		rule.head = literal("block", { constantTerm(blockPc, 8) });
		while (true) {
			auto const& [pc, decoded] = instructions[index];
			uint32_t word = options.addAsSub ? plantAddAsSub(decoded.word, decoded.length) : decoded.word;
			releng::Term wordTerm = constantTerm(word, decoded.length), pcTerm = constantTerm(pc, 8);
			index++;
			switch (decoded.control) {
			case CONTROL_NONE:
				rule.body.push_back(literal("rv", { wordTerm, pcTerm }));
				break;
			case CONTROL_JUMP:
				rule.body.push_back(literal("jump", { wordTerm, pcTerm, constantTerm(decoded.target, 8) }));
				break;
			case CONTROL_BRANCH: {
				uint64_t taken = decoded.target, fallen = pc + decoded.length;
				if (options.swapBranchTargets)
					std::swap(taken, fallen);
				rule.body.push_back(
				    literal("branch", { wordTerm, pcTerm, constantTerm(taken, 8), constantTerm(fallen, 8) }));
			} break;
			case CONTROL_INDIRECT:
				rule.body.push_back(literal("indirect", { wordTerm, pcTerm }));
				break;
			case CONTROL_ECALL:
				rule.body.push_back(literal("ecall", { wordTerm, pcTerm }));
				break;
			case CONTROL_HALT:
				rule.body.push_back(literal("halt", { pcTerm }));
				break;
			}
			if (decoded.control != CONTROL_NONE)
				break;
			bool atEnd = index >= instructions.size(), split = rule.body.size() >= MAX_BODY_LITERALS;
			uint64_t nextPc = atEnd ? 0 : instructions[index].first;
			if (atEnd || nextPc != pc + decoded.length) {
				rule.body.push_back(literal("halt", { constantTerm(pc + decoded.length, 8) }));
				break;
			}
			if (split || leaders.contains(nextPc)) {
				rule.body.push_back(literal("fall", { constantTerm(nextPc, 8) }));
				break;
			}
		}
		rules.push_back(releng::serializeRule(rule));
	}
	std::string out;
	auto put32 = [&](uint32_t value) {
		for (int i = 0; i < 4; i++)
			out.push_back((char)(value >> (8 * i)));
	};
	put32((uint32_t)rules.size());
	for (std::string const& rule : rules) {
		put32((uint32_t)rule.size());
		out += rule;
	}
	return out;
}

// --- evaluation ---------------------------------------------------------------------------------------------
enum StepKind : uint8_t { STEP_WORD, STEP_COMPRESSED, STEP_OP_FP };
// An op literal with its fields decoded at load, so the hot FP ops skip stepWord's decode and dispatch.
struct Step {
	uint32_t word = 0;
	uint8_t length = 4;
	StepKind kind = STEP_WORD;
	uint8_t rd = 0, f3 = 0, rs1 = 0, rs2 = 0, f7 = 0;
};
inline Step makeStep(uint32_t word, uint8_t length) {
	Step step;
	step.word = word;
	step.length = length;
	if (length == 2) {
		step.kind = STEP_COMPRESSED;
		uint32_t funct3 = (word >> 13) & 7;
		if ((word & 3) == 1 && (funct3 == 6 || funct3 == 7)) { // C.BEQZ / C.BNEZ as BEQ / BNE against x0
			step.f3 = funct3 == 6 ? 0 : 1;
			step.rs1 = ((word >> 7) & 7) + 8;
			step.rs2 = 0;
		}
	} else if ((word & 0x7f) == 0x63) { // a branch ends its block; only its fields are read
		step.f3 = (word >> 12) & 7;
		step.rs1 = (word >> 15) & 0x1f;
		step.rs2 = (word >> 20) & 0x1f;
	} else if ((word & 0x7f) == 0x53) {
		step.kind = STEP_OP_FP;
		step.rd = (word >> 7) & 0x1f;
		step.f3 = (word >> 12) & 7;
		step.rs1 = (word >> 15) & 0x1f;
		step.rs2 = (word >> 20) & 0x1f;
		step.f7 = (word >> 25) & 0x7f;
	}
	return step;
}
constexpr int32_t NO_BLOCK = -1;
// Successors are resolved to block indices at load, so only an indirect jump looks a pc up.
struct Block {
	uint32_t firstStep = 0, stepCount = 0;
	ControlKind control = CONTROL_NONE; // CONTROL_NONE here = fall(target)
	Step last{};
	uint64_t lastPc = 0, target = 0, fallen = 0;
	int32_t targetBlock = NO_BLOCK, fallenBlock = NO_BLOCK;
};

inline uint64_t constantValue(releng::Term const& term) {
	uint64_t value = 0;
	for (size_t i = 0; i < term.constant.size(); i++)
		value |= (uint64_t)(uint8_t)term.constant[i] << (8 * i);
	return value;
}

struct KanrenWorld {
	std::vector<Block> blocks;
	std::vector<Step> steps;
	std::vector<int32_t> blockAt; // (pc - lowestPc) / 2 -> block index
	uint64_t lowestPc = 0;
	uint64_t gates = 0; // kernel steps: one per functional op, one per suspension, two per branch guard
	uint64_t missingPc = 0;

	int32_t lookup(uint64_t pc) const {
		uint64_t slot = (pc - lowestPc) >> 1;
		return (pc & 1) == 0 && pc >= lowestPc && slot < blockAt.size() ? blockAt[slot] : NO_BLOCK;
	}

	bool load(std::string const& ruleSet) {
		size_t offset = 0;
		auto get32 = [&](uint32_t& r_value) {
			if (offset + 4 > ruleSet.size())
				return false;
			r_value = 0;
			for (int i = 0; i < 4; i++)
				r_value |= (uint32_t)(uint8_t)ruleSet[offset + i] << (8 * i);
			offset += 4;
			return true;
		};
		uint32_t count = 0;
		if (!get32(count))
			return false;
		std::vector<uint64_t> heads;
		for (uint32_t i = 0; i < count; i++) {
			uint32_t length = 0;
			if (!get32(length) || offset + length > ruleSet.size())
				return false;
			releng::Rule rule;
			if (!releng::deserializeRule(ByteView(ruleSet.data() + offset, length), rule) || rule.body.empty())
				return false;
			offset += length;
			Block block;
			block.firstStep = (uint32_t)steps.size();
			for (size_t literalIndex = 0; literalIndex < rule.body.size(); literalIndex++) {
				releng::Literal const& bodyLiteral = rule.body[literalIndex];
				auto const& arguments = bodyLiteral.arguments;
				bool isLast = literalIndex + 1 == rule.body.size();
				if (bodyLiteral.predicate == "rv" && !isLast) {
					steps.push_back(
					    makeStep((uint32_t)constantValue(arguments[0]), (uint8_t)arguments[0].constant.size()));
					continue;
				}
				if (!isLast)
					return false;
				if (bodyLiteral.predicate == "fall") {
					block.control = CONTROL_NONE;
					block.target = constantValue(arguments[0]);
					continue;
				}
				if (bodyLiteral.predicate == "halt") {
					block.control = CONTROL_HALT;
					continue;
				}
				block.last = makeStep((uint32_t)constantValue(arguments[0]), (uint8_t)arguments[0].constant.size());
				block.lastPc = constantValue(arguments[1]);
				if (bodyLiteral.predicate == "jump") {
					block.control = CONTROL_JUMP;
					block.target = constantValue(arguments[2]);
				} else if (bodyLiteral.predicate == "branch") {
					block.control = CONTROL_BRANCH;
					block.target = constantValue(arguments[2]);
					block.fallen = constantValue(arguments[3]);
				} else if (bodyLiteral.predicate == "indirect") {
					block.control = CONTROL_INDIRECT;
				} else if (bodyLiteral.predicate == "ecall") {
					block.control = CONTROL_ECALL;
				} else {
					return false;
				}
			}
			block.stepCount = (uint32_t)steps.size() - block.firstStep;
			heads.push_back(constantValue(rule.head.arguments[0]));
			blocks.push_back(block);
		}
		if (offset != ruleSet.size() || heads.empty())
			return false;
		lowestPc = *std::min_element(heads.begin(), heads.end());
		uint64_t highestPc = *std::max_element(heads.begin(), heads.end());
		blockAt.assign((size_t)((highestPc - lowestPc) >> 1) + 1, NO_BLOCK);
		for (size_t i = 0; i < heads.size(); i++)
			blockAt[(heads[i] - lowestPc) >> 1] = (int32_t)i;
		for (Block& block : blocks) {
			block.targetBlock = lookup(block.target);
			block.fallenBlock = lookup(block.fallen);
		}
		return true;
	}

	static FlowRV::StepR execute(FlowRV& machine, Step step) {
		switch (step.kind) {
		case STEP_COMPRESSED:
			return machine.stepCompressed(step.word);
		case STEP_OP_FP:
			return machine.stepOpFpDecoded(step.word, step.rd, step.f3, step.rs1, step.rs2, step.f7);
		default:
			return machine.stepWord(step.word);
		}
	}

	FlowRV::RunR runSlice(FlowRV& machine, IIoDriver& io, uint64_t maxInstructions) {
		machine.io = &io;
		FlowRV::discardHostFlags();
		FlowRV::RunR result = runSliceSteps(machine, maxInstructions);
		machine.foldHostFlags();
		return result;
	}

	FlowRV::RunR fault(FlowRV& machine) {
		missingPc = machine.pc;
		machine.faulted = true;
		return FlowRV::R_FAULT;
	}

	// Flattened: the op semantics inline into this loop, which keeps the machine in registers across a block.
	[[gnu::flatten]] FlowRV::RunR runSliceSteps(FlowRV& machine, uint64_t maxInstructions) {
		// Locals, not members: a guest store may alias any uint64_t, so members would reload every block.
		uint64_t sliceStart = machine.instrs, gateCount = 0;
		Block const* blockTable = blocks.data();
		Step const* stepTable = steps.data();
		FlowRV::RunR result = FlowRV::R_EXIT;
		int32_t current = lookup(machine.pc);
		while (!machine.exited) {
			if (machine.instrs - sliceStart >= maxInstructions) {
				result = FlowRV::R_BUDGET;
				break;
			}
			if (current == NO_BLOCK) {
				result = fault(machine);
				break;
			}
			Block const& block = blockTable[current];
			Step const* step = stepTable + block.firstStep;
			Step const* end = step + block.stepCount;
			bool failed = false;
			for (; step != end; ++step) {
				if (execute(machine, *step) != FlowRV::OK) {
					failed = true;
					break;
				}
			}
			if (failed) {
				result = fault(machine);
				break;
			}
			gateCount += block.stepCount + 1; // the ops, then the successor's suspension
			bool stop = false;
			switch (block.control) {
			case CONTROL_NONE:
				machine.pc = block.target;
				current = block.targetBlock;
				break;
			case CONTROL_HALT:
				result = fault(machine);
				stop = true;
				break;
			case CONTROL_JUMP:
				if (execute(machine, block.last) != FlowRV::OK) {
					result = fault(machine);
					stop = true;
					break;
				}
				machine.pc = block.target;
				current = block.targetBlock;
				gateCount++;
				break;
			case CONTROL_BRANCH: { // the guard on decoded fields (every branch form has them); FlowRV's branchTaken
				Step const& last = block.last;
				bool taken = FlowRV::branchTaken(last.f3, machine.x[last.rs1], machine.x[last.rs2]);
				machine.instrs++;
				machine.pc = taken ? block.target : block.fallen;
				current = taken ? block.targetBlock : block.fallenBlock;
				gateCount += 3; // the op, the guard that holds, the guard that fails
			} break;
			case CONTROL_INDIRECT:
				if (execute(machine, block.last) != FlowRV::OK) {
					result = fault(machine);
					stop = true;
					break;
				}
				current = lookup(machine.pc);
				gateCount++;
				break;
			case CONTROL_ECALL:
				if (execute(machine, block.last) != FlowRV::ECALL) {
					result = fault(machine);
					stop = true;
					break;
				}
				gateCount++;
				if (machine.serveEcall()) {
					result = FlowRV::R_TICK;
					stop = true;
					break;
				}
				if (machine.exited) { // only a syscall ends the guest
					result = FlowRV::R_EXIT;
					stop = true;
					break;
				}
				current = lookup(machine.pc);
				break;
			}
			if (stop)
				break;
		}
		gates += gateCount;
		return result;
	}
};

} // namespace kanren
} // namespace netphys

#endif // FDBSERVER_NETPHYS_FLOWRVKANREN_H
