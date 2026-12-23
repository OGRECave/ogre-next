#version ogre_glsl_ver_430

vulkan_layout( location = 0 ) out vec4 fragColour;

vulkan_layout( ogre_t0 ) uniform texture2D testTexture;
vulkan( layout( ogre_s0 ) uniform sampler samplerState );

vulkan_layout( location = 0 )
in block
{
    vec2 uv0;
} inPs;


void main()
{
    fragColour = texture( vkSampler2D( testTexture, samplerState ), inPs.uv0.xy );
}
