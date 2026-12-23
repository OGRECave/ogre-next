#version ogre_glsl_ver_430

/*
Match the quad vertex shader's standard layout in set 0 and bind
the UAV at slot 1 (starting_slot 1 + uav 0) in a separate set.

## ROOT LAYOUT BEGIN
{
    "0" :
    {
        "has_params" : ["vs", "ps"],
        "samplers" : [0, 4],
        "textures" : [0, 4]
    },
    "1" :
    {
        "baked" : true,
        "uav_textures" : [1, 2]
    }
}
## ROOT LAYOUT END
*/

layout( vulkan( ogre_u1 ) vk_comma rgba8 ) uniform restrict writeonly image2D testTexture;

vulkan_layout( location = 0 )
in block
{
    vec2 uv0;
} inPs;

void main()
{
    imageStore( testTexture, ivec2(gl_FragCoord.xy), vec4( inPs.uv0.xy, 0.0f, 1.0f ) );
}
