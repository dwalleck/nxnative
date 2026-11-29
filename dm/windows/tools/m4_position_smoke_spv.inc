// Minimal SPIR-V 1.0 vertex shader: location 0 to Position, PointSize = 1.
static const uint32_t position_spv[] = {
    0x07230203, 0x00010000, 0, 21, 0,
    OP(2, 17), 1,                               // OpCapability Shader
    OP(3, 14), 0, 1,                            // OpMemoryModel Logical GLSL450
    OP(7, 15), 0, 9, 0x6e69616d, 0, 7, 8,       // OpEntryPoint Vertex %9 "main" %7 %8
    OP(4, 71), 7, 30, 0,                        // OpDecorate %7 Location 0
    OP(3, 71), 12, 2,                           // OpDecorate %12 Block (gl_PerVertex)
    OP(5, 72), 12, 0, 11, 0,                     // OpMemberDecorate %12 0 BuiltIn Position
    OP(5, 72), 12, 1, 11, 1,                     // OpMemberDecorate %12 1 BuiltIn PointSize
    OP(2, 19), 1,                               // %1 = OpTypeVoid
    OP(3, 22), 2, 32,                           // %2 = OpTypeFloat 32
    OP(4, 23), 3, 2, 4,                         // %3 = OpTypeVector %2 4
    OP(4, 32), 4, 1, 3,                         // %4 = OpTypePointer Input %3
    OP(4, 30), 12, 3, 2,                        // %12 = OpTypeStruct %3 %2
    OP(4, 32), 5, 3, 12,                        // %5 = OpTypePointer Output %12
    OP(4, 32), 13, 3, 3,                        // %13 = OpTypePointer Output %3
    OP(4, 32), 14, 3, 2,                        // %14 = OpTypePointer Output %2
    OP(4, 21), 15, 32, 0,                       // %15 = OpTypeInt 32 0
    OP(4, 43), 15, 16, 0,                       // %16 = OpConstant %15 0
    OP(4, 43), 15, 17, 1,                       // %17 = OpConstant %15 1
    OP(4, 43), 2, 18, 0x3f800000,                // %18 = OpConstant %2 1.0
    OP(3, 33), 6, 1,                            // %6 = OpTypeFunction %1
    OP(4, 59), 4, 7, 1,                         // %7 = OpVariable %4 Input
    OP(4, 59), 5, 8, 3,                         // %8 = OpVariable %5 Output
    OP(5, 54), 1, 9, 0, 6,                      // %9 = OpFunction %1 None %6
    OP(2, 248), 10,                             // %10 = OpLabel
    OP(4, 61), 3, 11, 7,                        // %11 = OpLoad %3 %7
    OP(5, 65), 13, 19, 8, 16,                   // %19 = OpAccessChain %13 %8 %16
    OP(3, 62), 19, 11,                          // OpStore %19 %11
    OP(5, 65), 14, 20, 8, 17,                   // %20 = OpAccessChain %14 %8 %17
    OP(3, 62), 20, 18,                          // OpStore %20 %18
    OP(1, 253), OP(1, 56),                      // OpReturn, OpFunctionEnd
};
