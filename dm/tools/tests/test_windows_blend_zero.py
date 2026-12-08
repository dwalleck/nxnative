"""The Windows Vulkan pixel-shader guard for a NaN colour under a zero blend weight.

Needs no game and no GPU. Set DM_M4_BLEND_ZERO_SMOKE_EXE to the program that
dm/windows/tools/build_blend_zero_smoke.cmd builds; spirv-as, spirv-val and
spirv-dis must be on PATH (SPIRV-Tools).
"""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

SMOKE = os.environ.get('DM_M4_BLEND_ZERO_SMOKE_EXE')
TOOLS = all(shutil.which(tool) for tool in ('spirv-as', 'spirv-val', 'spirv-dis'))
SPEC_ID = 0x4e56425a  # DM_M4_BLEND_ZERO_SPEC_ID

# Two float4 colour outputs, a second blend source that is not a stored
# colour, an integer output, and two returns in the entry point.
FRAGMENT = '''
               OpCapability Shader
               OpMemoryModel Logical GLSL450
               OpEntryPoint Fragment %main "main" %colour0 %colour1 %source1 %ids %coord
               OpExecutionMode %main OriginUpperLeft
               OpDecorate %colour0 Location 0
               OpDecorate %colour1 Location 2
               OpDecorate %source1 Location 0
               OpDecorate %source1 Index 1
               OpDecorate %ids Location 3
               OpDecorate %coord BuiltIn FragCoord
       %void = OpTypeVoid
       %func = OpTypeFunction %void
      %float = OpTypeFloat 32
      %vec4f = OpTypeVector %float 4
        %int = OpTypeInt 32 1
      %vec4i = OpTypeVector %int 4
       %bool = OpTypeBool
    %out_ptr = OpTypePointer Output %vec4f
   %outi_ptr = OpTypePointer Output %vec4i
     %in_ptr = OpTypePointer Input %vec4f
    %colour0 = OpVariable %out_ptr Output
    %colour1 = OpVariable %out_ptr Output
    %source1 = OpVariable %out_ptr Output
        %ids = OpVariable %outi_ptr Output
      %coord = OpVariable %in_ptr Input
       %half = OpConstant %float 0.5
       %main = OpFunction %void None %func
      %entry = OpLabel
      %value = OpLoad %vec4f %coord
          %x = OpCompositeExtract %float %value 0
       %left = OpFOrdLessThan %bool %x %half
               OpStore %colour0 %value
               OpStore %colour1 %value
               OpStore %source1 %value
               OpSelectionMerge %join None
               OpBranchConditional %left %early %join
      %early = OpLabel
               OpReturn
       %join = OpLabel
               OpReturn
               OpFunctionEnd
'''

VERTEX = '''
               OpCapability Shader
               OpMemoryModel Logical GLSL450
               OpEntryPoint Vertex %main "main" %position
               OpDecorate %position BuiltIn Position
       %void = OpTypeVoid
       %func = OpTypeFunction %void
      %float = OpTypeFloat 32
      %vec4f = OpTypeVector %float 4
    %out_ptr = OpTypePointer Output %vec4f
   %position = OpVariable %out_ptr Output
       %zero = OpConstantNull %vec4f
       %main = OpFunction %void None %func
      %entry = OpLabel
               OpStore %position %zero
               OpReturn
               OpFunctionEnd
'''


@unittest.skipUnless(SMOKE and TOOLS, 'requires DM_M4_BLEND_ZERO_SMOKE_EXE and SPIRV-Tools on PATH')
class BlendZeroGuard(unittest.TestCase):
    def guard(self, text, expected):
        with tempfile.TemporaryDirectory() as work:
            work = Path(work)
            (work / 'in.spvasm').write_text(text, encoding='ascii')
            run = lambda *command: subprocess.run(command, check=True, capture_output=True, timeout=30)
            run('spirv-as', '--target-env', 'vulkan1.2', str(work / 'in.spvasm'), '-o', str(work / 'in.spv'))
            run('spirv-val', '--target-env', 'vulkan1.2', str(work / 'in.spv'))
            run(SMOKE, str(work / 'in.spv'), str(work / 'out.spv'), expected)
            run('spirv-val', '--target-env', 'vulkan1.2', str(work / 'out.spv'))
            before = (work / 'in.spv').read_bytes()
            after = (work / 'out.spv').read_bytes()
            listing = run('spirv-dis', '--raw-id', str(work / 'out.spv')).stdout.decode()
            return before, after, listing

    def test_fragment_outputs_are_guarded_at_every_return(self):
        _, _, listing = self.guard(FRAGMENT, 'guarded')
        spec = re.findall(rf'OpDecorate (%\d+) SpecId {SPEC_ID}\b', listing)
        self.assertEqual(len(spec), 1)
        self.assertRegex(listing, rf'{spec[0]} = OpSpecConstant %\d+ 0\b')
        # Two float4 colour outputs at two returns; not the second blend
        # source and not the integer output.
        self.assertEqual(len(re.findall(r'= OpSelect ', listing)), 4)
        shifts = {int(value) for value in re.findall(r'= OpConstant %\d+ (\d+)\s*$', listing, re.M)}
        self.assertLessEqual({0, 4}, shifts)  # two bits a location: locations 0 and 2
        body = listing[listing.index('OpFunction'):]
        for block in body.split('OpLabel')[1:]:
            if 'OpReturn' in block:
                self.assertEqual(block.count('= OpSelect '), 2, block)

    def test_vertex_module_is_unchanged(self):
        before, after, _ = self.guard(VERTEX, 'unchanged')
        self.assertEqual(before, after)


if __name__ == '__main__':
    unittest.main()
