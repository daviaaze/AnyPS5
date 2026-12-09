#include "Optimization/include/Optimization/DrawBaseLowering.hpp"

#include "IntermediateRepresentation/include/IntermediateRepresentation/IrProgram.hpp"

#include <algorithm>
#include <initializer_list>

namespace ShaderRecompiler {
namespace {

class EntryPlacer {
public:
    explicit EntryPlacer(IrProgram& program) : program(program), entry(*program.BlockOrder().front()), first(entry.Instructions().empty() ? nullptr : entry.Instructions().front()) {}

    IrValue& Place(IrOpcode opcode, std::initializer_list<IrValue*> arguments) {
        auto& value = program.CreateValue(opcode, IrType::U32);
        for (auto* argument : arguments) value.AddArgument(argument);
        if (first != nullptr) entry.InsertInstructionBefore(first, &value);
        else entry.AppendInstruction(&value);
        return value;
    }

    IrValue& Builtin(StageInputKind kind) {
        return Place(IrOpcode::GetBuiltin, {&constant(static_cast<std::uint32_t>(kind)), &constant(0u)});
    }

private:
    IrValue& constant(std::uint32_t bits) {
        auto& value = program.CreateValue(IrOpcode::Void, IrType::U32);
        value.SetImmediateU32(bits);
        return value;
    }

    IrProgram& program;
    IrBlock& entry;
    IrValue* first;
};

struct Dimension {
    std::int32_t sgpr;
    StageInputKind index;
    StageInputKind base;
    std::int32_t& offsetSgpr;
    bool& shared;
    bool conflict;

    bool CanLower(std::int32_t otherOffsetSgpr) const {
        return sgpr >= 0 && !conflict && sgpr != otherOffsetSgpr && (offsetSgpr < 0 || (offsetSgpr == sgpr && shared));
    }
};

void LowerDimension(IrProgram& program, EntryPlacer& placer, const Dimension& dim) {
    IrValue* base = nullptr;
    for (const auto& block : program.Blocks()) {
        for (auto* inst : block->Instructions()) {
            if (inst->Opcode() != IrOpcode::GetUserData || !inst->HasUses()) continue;
            const auto* operand = inst->Argument(0)->Resolve();
            if (operand->Register().index != static_cast<std::uint32_t>(dim.sgpr)) continue;
            if (base == nullptr) base = &placer.Builtin(dim.base);
            inst->ReplaceAllUsesWith(base);
        }
    }
    if (base == nullptr) return;

    if (dim.offsetSgpr < 0) {
        IrValue* raw = nullptr;
        IrValue* adjusted = nullptr;
        for (const auto& block : program.Blocks()) {
            for (auto* inst : block->Instructions()) {
                if (inst == raw || inst->Opcode() != IrOpcode::GetBuiltin || !inst->HasUses() || inst->Argument(0)->Resolve()->ImmediateU32() != static_cast<std::uint32_t>(dim.index)) continue;
                if (adjusted == nullptr) {
                    raw = &placer.Builtin(dim.index);
                    adjusted = &placer.Place(IrOpcode::ISub32, {raw, base});
                }
                inst->ReplaceAllUsesWith(adjusted);
            }
        }
    }

    dim.offsetSgpr = dim.sgpr;
    dim.shared = false;
}

}

void LowerDrawBaseRegisters(IrProgram& program, std::int32_t vertexSgpr, std::int32_t instanceSgpr) {
    if (vertexSgpr == instanceSgpr) return;
    auto& info = program.Info();
    const Dimension vertex{vertexSgpr, StageInputKind::VertexIndex, StageInputKind::BaseVertex, info.vertexOffsetSgpr, info.vertexOffsetShared, info.vertexOffsetConflict};
    const Dimension instance{instanceSgpr, StageInputKind::InstanceIndex, StageInputKind::BaseInstance, info.instanceOffsetSgpr, info.instanceOffsetShared, info.instanceOffsetConflict};
    const bool lowerVertex = vertex.CanLower(info.instanceOffsetSgpr);
    const bool lowerInstance = instance.CanLower(info.vertexOffsetSgpr);
    if (!lowerVertex && !lowerInstance) return;
    const bool hasAttributes = ((lowerVertex && vertex.offsetSgpr < 0) || (lowerInstance && instance.offsetSgpr < 0)) && std::ranges::any_of(program.Blocks(), [](const auto& block) {
        return std::ranges::any_of(block->Instructions(), [](const IrValue* inst) { return inst->Opcode() == IrOpcode::GetAttribute; });
    });
    EntryPlacer placer(program);
    if (lowerVertex && (!hasAttributes || vertex.offsetSgpr >= 0)) LowerDimension(program, placer, vertex);
    if (lowerInstance && (!hasAttributes || instance.offsetSgpr >= 0)) LowerDimension(program, placer, instance);
}

}
