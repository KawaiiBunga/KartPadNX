// 1:1 copy by draw (backend_commands.cpp draw_copy, with text_vsh.glsl): destination pixel p reads source
// texel p + offset with texelFetch, so no filtering touches the image. Copies out of hardware-compressed
// render targets go through here: the copy engine reads compressed colour slowly and compressed depth wrongly.
#version 460
layout(location=0) out vec4 color;
layout(binding=0) uniform sampler2D image;
layout(std140, binding=0) uniform Copy { ivec4 offset; };
void main() { color = texelFetch(image, ivec2(gl_FragCoord.xy) + offset.xy, 0); }
