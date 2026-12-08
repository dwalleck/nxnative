#version 450
layout(set = 1, binding = 1) uniform sampler2DArray pressure_image;
layout(set = 1, binding = 2) uniform sampler2DArrayShadow source_depth;
layout(set = 1, binding = 3) uniform sampler2DArrayShadow alias_depth;
layout(location = 0) out vec4 color;

void main()
{
    vec4 depth_coord = vec4(0.5, 0.5, 3.0, 0.5);
    color = vec4(texture(source_depth, depth_coord),
                 texture(alias_depth, depth_coord),
                 texture(pressure_image, vec3(0.5, 0.5, 1.0)).b, 1.0);
}
