#ifndef CORE_SHADER_RECOMPILIER_OPTIMIZATION_INCLUDE_OPTIMIZATION_DRAWBASELOWERING_HPP
#define CORE_SHADER_RECOMPILIER_OPTIMIZATION_INCLUDE_OPTIMIZATION_DRAWBASELOWERING_HPP

#include <cstdint>

namespace ShaderRecompiler {

class IrProgram;

void LowerDrawBaseRegisters(IrProgram& program, std::int32_t vertexSgpr, std::int32_t instanceSgpr);

}

#endif
