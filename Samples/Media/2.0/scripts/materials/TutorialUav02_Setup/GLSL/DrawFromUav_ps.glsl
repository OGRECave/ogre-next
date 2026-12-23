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

vulkan_layout( location = 0 ) out vec4 fragColour;

layout( vulkan( ogre_u1 ) vk_comma r32ui ) uniform restrict readonly uimage2D testTexture;

void main()
{
    fragColour = unpackUnorm4x8( imageLoad( testTexture, ivec2(gl_FragCoord.xy) ).x );
}
