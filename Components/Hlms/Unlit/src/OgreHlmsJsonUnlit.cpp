/*
-----------------------------------------------------------------------------
This source file is part of OGRE-Next
    (Object-oriented Graphics Rendering Engine)
For the latest info, see http://www.ogre3d.org/

Copyright (c) 2000-2014 Torus Knot Software Ltd

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
-----------------------------------------------------------------------------
*/

#include "OgreHlmsJsonUnlit.h"

#if !OGRE_NO_JSON

#    include "OgreHlmsManager.h"
#    include "OgreLogManager.h"
#    include "OgreLwString.h"
#    include "OgreStringConverter.h"
#    include "OgreTextureFilters.h"
#    include "OgreTextureGpuManager.h"

#    if defined( __GNUC__ ) && !defined( __clang__ )
#        pragma GCC diagnostic push
#        pragma GCC diagnostic ignored "-Wclass-memaccess"
#    endif
#    if defined( __clang__ )
#        pragma clang diagnostic push
#        pragma clang diagnostic ignored "-Wimplicit-int-float-conversion"
#        pragma clang diagnostic ignored "-Wdeprecated-copy"
#    endif
#    include "rapidjson/document.h"
#    if defined( __clang__ )
#        pragma clang diagnostic pop
#    endif
#    if defined( __GNUC__ ) && !defined( __clang__ )
#        pragma GCC diagnostic pop
#    endif

namespace Ogre
{
    extern const String c_unlitBlendModes[];

    static uint8 swizzleStrToMask( char c )
    {
        switch( c )
        {
        case 'r':
        case 'R':
            return HlmsUnlitDatablock::R_MASK;
        case 'g':
        case 'G':
            return HlmsUnlitDatablock::G_MASK;
        case 'b':
        case 'B':
            return HlmsUnlitDatablock::B_MASK;
        case 'a':
        case 'A':
            return HlmsUnlitDatablock::A_MASK;
        default:
            return 0xFFu;
        }
    }
    //-----------------------------------------------------------------------------------
    static char swizzleMaskToStr( uint8 mask )
    {
        if( mask == HlmsUnlitDatablock::R_MASK )
            return 'r';
        if( mask == HlmsUnlitDatablock::G_MASK )
            return 'g';
        if( mask == HlmsUnlitDatablock::B_MASK )
            return 'b';
        return 'a';
    }
    //-----------------------------------------------------------------------------------
    HlmsJsonUnlit::HlmsJsonUnlit( HlmsManager *hlmsManager, TextureGpuManager *textureManager ) :
        mHlmsManager( hlmsManager ),
        mTextureManager( textureManager )
    {
    }
    //-----------------------------------------------------------------------------------
    UnlitBlendModes HlmsJsonUnlit::parseBlendMode( const char *value )
    {
        for( int i = 0; i < NUM_UNLIT_BLEND_MODES; ++i )
        {
            if( !strcmp( value, c_unlitBlendModes[i].c_str() ) )
                return static_cast<UnlitBlendModes>( i );
        }

        return UNLIT_BLEND_NORMAL_NON_PREMUL;
    }
    //-----------------------------------------------------------------------------------
    void HlmsJsonUnlit::parseAnimation( const rapidjson::Value &jsonArray, Matrix4 &mat )
    {
        const rapidjson::SizeType arraySize = std::min( 4u, jsonArray.Size() );
        for( rapidjson::SizeType i = 0; i < arraySize; ++i )
        {
            const rapidjson::Value &jasonInnerArray = jsonArray[i];
            if( jasonInnerArray.IsArray() )
            {
                const rapidjson::SizeType innerArraySize = std::min( 4u, jasonInnerArray.Size() );
                for( rapidjson::SizeType j = 0; j < innerArraySize; ++j )
                {
                    if( jasonInnerArray[j].IsNumber() )
                        mat[i][j] = static_cast<float>( jasonInnerArray[j].GetDouble() );
                }
            }
        }
    }
    //-----------------------------------------------------------------------------------
    void HlmsJsonUnlit::loadTexture( const rapidjson::Value &json, const HlmsJson::NamedBlocks &blocks,
                                     uint8 textureType, HlmsUnlitDatablock *datablock,
                                     const String &resourceGroup )
    {
        TextureGpu *texture = 0;
        HlmsSamplerblock const *samplerblock = 0;

        rapidjson::Value::ConstMemberIterator itor = json.FindMember( "texture" );
        if( itor != json.MemberEnd() &&
            ( itor->value.IsString() ||
              ( itor->value.IsArray() && itor->value.Size() == 2u && itor->value[0].IsString() &&
                ( itor->value[1].IsString() || itor->value[1].IsBool() ) ) ||
              ( itor->value.IsArray() && itor->value.Size() == 3u && itor->value[0].IsString() &&
                itor->value[1].IsString() && itor->value[2].IsBool() ) ) )
        {
            char const *textureName = 0;
            char const *aliasName = 0;

            uint32 textureFilters =
                datablock->getDefaultGenerateMipmaps() ? TextureFilter::TypeGenerateDefaultMipmaps : 0u;

            if( !itor->value.IsArray() )
            {
                textureName = itor->value.GetString();
                aliasName = textureName;
            }
            else
            {
                textureName = itor->value[0].GetString();
                if( itor->value[1].IsBool() )
                {
                    aliasName = textureName;
                    // Texture is specifically overriding mipmap behavior
                    if( itor->value[1].GetBool() )
                        textureFilters |= TextureFilter::TypeGenerateDefaultMipmaps;
                    else
                        textureFilters = 0u;
                }
                else
                {
                    aliasName = itor->value[1].GetString();
                    if( itor->value.Size() == 3u )
                    {
                        // Texture is specifically overriding mipmap behavior
                        if( itor->value[2].GetBool() )
                            textureFilters |= TextureFilter::TypeGenerateDefaultMipmaps;
                        else
                            textureFilters = 0u;
                    }
                }
            }
            const uint32 textureFlags =
                TextureFlags::AutomaticBatching | TextureFlags::PrefersLoadingFromFileAsSRGB;
            texture = mTextureManager->createOrRetrieveTexture(
                textureName, aliasName, GpuPageOutStrategy::Discard, textureFlags, TextureTypes::Type2D,
                resourceGroup, textureFilters );
        }

        itor = json.FindMember( "sampler" );
        if( itor != json.MemberEnd() && itor->value.IsString() )
        {
            map<LwConstString, const HlmsSamplerblock *>::type::const_iterator it =
                blocks.samplerblocks.find( LwConstString::FromUnsafeCStr( itor->value.GetString() ) );
            if( it != blocks.samplerblocks.end() )
            {
                samplerblock = it->second;
                mHlmsManager->addReference( samplerblock );
            }
        }

        itor = json.FindMember( "blendmode" );
        if( itor != json.MemberEnd() && itor->value.IsString() )
            datablock->setBlendMode( textureType, parseBlendMode( itor->value.GetString() ) );

        itor = json.FindMember( "uv" );
        if( itor != json.MemberEnd() && itor->value.IsUint() )
        {
            unsigned uv = itor->value.GetUint();
            datablock->setTextureUvSource( textureType, static_cast<uint8>( uv ) );
        }

        itor = json.FindMember( "swizzle" );
        if( itor != json.MemberEnd() && itor->value.IsString() )
        {
            const char *swizzleStr = itor->value.GetString();
            bool valid = strlen( swizzleStr ) == 4u;
            uint8 swizzle[4] = { HlmsUnlitDatablock::R_MASK, HlmsUnlitDatablock::G_MASK,
                                 HlmsUnlitDatablock::B_MASK, HlmsUnlitDatablock::A_MASK };
            if( valid )
            {
                for( size_t i = 0u; i < 4u && valid; ++i )
                {
                    swizzle[i] = swizzleStrToMask( swizzleStr[i] );
                    valid = swizzle[i] != 0xFFu;
                }
            }

            if( valid )
            {
                datablock->setTextureSwizzle( textureType, swizzle[0], swizzle[1], swizzle[2],
                                              swizzle[3] );
            }
            else
            {
                LogManager::getSingleton().logMessage(
                    "WARNING: JSON datablock '" + *datablock->getNameStr() + "': Invalid swizzle '" +
                        swizzleStr + "' for diffuse_map" + StringConverter::toString( textureType ) +
                        ". Expected exactly 4 characters from 'rgba'. Ignoring.",
                    LML_CRITICAL );
            }
        }

        Matrix4 mat = Matrix4::IDENTITY;
        itor = json.FindMember( "animate" );
        if( itor != json.MemberEnd() && itor->value.IsArray() )
        {
            parseAnimation( itor->value, mat );
            datablock->setEnableAnimationMatrix( textureType, true );
            datablock->setAnimationMatrix( textureType, mat );
        }

        if( texture )
        {
            if( !samplerblock )
                samplerblock = mHlmsManager->getSamplerblock( HlmsSamplerblock() );
            datablock->_setTexture( textureType, texture, samplerblock );
        }
        else if( samplerblock )
            datablock->_setSamplerblock( textureType, samplerblock );
    }
    //-----------------------------------------------------------------------------------
    void HlmsJsonUnlit::loadMaterial( const rapidjson::Value &json, const HlmsJson::NamedBlocks &blocks,
                                      HlmsDatablock *datablock, const String &resourceGroup )
    {
        assert( dynamic_cast<HlmsUnlitDatablock *>( datablock ) );
        HlmsUnlitDatablock *unlitDatablock = static_cast<HlmsUnlitDatablock *>( datablock );

        rapidjson::Value::ConstMemberIterator itor = json.FindMember( "diffuse" );
        if( itor != json.MemberEnd() && itor->value.IsArray() )
        {
            const rapidjson::Value &array = itor->value;
            const rapidjson::SizeType arraySize = std::min( 4u, array.Size() );
            ColourValue col;
            for( rapidjson::SizeType i = 0; i < arraySize; ++i )
            {
                if( array[i].IsNumber() )
                    col[i] = static_cast<float>( array[i].GetDouble() );
            }
            unlitDatablock->setUseColour( true );
            unlitDatablock->setColour( col );
        }

        for( uint8 i = 0; i < NUM_UNLIT_TEXTURE_TYPES; ++i )
        {
            char tmpBuffer[64];
            LwString blockName( LwString::FromEmptyPointer( tmpBuffer, sizeof( tmpBuffer ) ) );
            blockName.a( "diffuse_map", i );
            itor = json.FindMember( blockName.c_str() );
            if( itor != json.MemberEnd() )
            {
                const rapidjson::Value &subobj = itor->value;
                loadTexture( subobj, blocks, i, unlitDatablock, resourceGroup );
            }
        }
    }
    //-----------------------------------------------------------------------------------
    void HlmsJsonUnlit::saveTexture( const char *blockName, uint8 textureType,
                                     const HlmsUnlitDatablock *datablock, String &outString,
                                     bool writeTexture )
    {
        outString += ",\n\t\t\t\"";
        outString += blockName;
        outString += "\" :\n\t\t\t{\n";

        const size_t currentOffset = outString.size();

        if( writeTexture )
        {
            TextureGpu *texture = datablock->getTexture( textureType );
            if( texture )
            {
                const bool bDefaultGenerateMipmaps = datablock->getDefaultGenerateMipmaps();

                const TextureGpuManager::ResourceEntry *entry =
                    mTextureManager->findEntry( texture->getName() );
                if( entry )
                {
                    // The texture may not have been loaded yet so we don't know if
                    // texture->getNumMipmaps() is valid.
                    const bool bHasMipmaps = entry->filters & TextureFilter::TypeGenerateDefaultMipmaps;

                    if( entry->name != entry->alias )
                    {
                        outString += ",\n\t\t\t\t\"texture\" : [\"";
                        outString += entry->name;
                        outString += "\", \"";
                        outString += entry->alias;
                        outString += "\"";
                        if( bDefaultGenerateMipmaps != bHasMipmaps )
                        {
                            outString += ", ";
                            outString += bHasMipmaps ? "true" : "false";
                        }
                        outString += "]";
                    }
                    else if( bDefaultGenerateMipmaps != bHasMipmaps )
                    {
                        outString += ",\n\t\t\t\t\"texture\" : [\"";
                        outString += entry->name;
                        outString += "\", ";
                        outString += bHasMipmaps ? "true" : "false";
                        outString += "]";
                    }
                    else
                    {
                        outString += ",\n\t\t\t\t\"texture\" : \"";
                        outString += entry->name;
                        outString += '"';
                    }
                }
            }

            const HlmsSamplerblock *samplerblock = datablock->getSamplerblock( textureType );
            if( samplerblock )
            {
                outString += ",\n\t\t\t\t\"sampler\" : ";
                outString += HlmsJson::getName( samplerblock );
            }

            if( textureType > 0 )
            {
                UnlitBlendModes blendMode = datablock->getBlendMode( textureType );

                if( blendMode != UNLIT_BLEND_NORMAL_NON_PREMUL )
                {
                    outString += ",\n\t\t\t\t\"blendmode\" : \"";
                    outString += c_unlitBlendModes[blendMode];
                    outString += '"';
                }
            }

            if( textureType < NUM_UNLIT_TEXTURE_TYPES &&
                datablock->getTextureUvSource( textureType ) != 0 )
            {
                outString += ",\n\t\t\t\t\"uv\" : ";
                outString += StringConverter::toString( datablock->getTextureUvSource( textureType ) );
            }

            if( textureType < NUM_UNLIT_TEXTURE_TYPES )
            {
                uint8 r, g, b, a;
                datablock->getTextureSwizzle( textureType, r, g, b, a );
                if( r != HlmsUnlitDatablock::R_MASK || g != HlmsUnlitDatablock::G_MASK ||
                    b != HlmsUnlitDatablock::B_MASK || a != HlmsUnlitDatablock::A_MASK )
                {
                    outString += ",\n\t\t\t\t\"swizzle\" : \"";
                    outString += swizzleMaskToStr( r );
                    outString += swizzleMaskToStr( g );
                    outString += swizzleMaskToStr( b );
                    outString += swizzleMaskToStr( a );
                    outString += '"';
                }
            }

            if( textureType < NUM_UNLIT_TEXTURE_TYPES &&
                datablock->getEnableAnimationMatrix( textureType ) )
            {
                Matrix4 mat = datablock->getAnimationMatrix( textureType );
                if( mat != Matrix4::IDENTITY )
                {
                    outString += ",\n\t\t\t\t\"animate\" : ";
                    outString += "\n\t\t\t\t[";

                    outString += "[";
                    outString += StringConverter::toString( mat[0][0] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[0][1] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[0][2] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[0][3] );
                    outString += ']';

                    outString += ",\n\t\t\t\t[";
                    outString += StringConverter::toString( mat[1][0] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[1][1] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[1][2] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[1][3] );
                    outString += ']';

                    outString += ",\n\t\t\t\t[";
                    outString += StringConverter::toString( mat[2][0] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[2][1] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[2][2] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[2][3] );
                    outString += ']';

                    outString += ",\n\t\t\t\t[";
                    outString += StringConverter::toString( mat[3][0] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[3][1] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[3][2] );
                    outString += ", ";
                    outString += StringConverter::toString( mat[3][3] );
                    outString += ']';

                    outString += "]";
                }
            }
        }

        if( outString.size() != currentOffset )
        {
            // Remove an extra comma and newline characters.
            outString.erase( currentOffset, 2 );
        }

        outString += "\n\t\t\t}";
    }
    //-----------------------------------------------------------------------------------
    void HlmsJsonUnlit::saveMaterial( const HlmsDatablock *datablock, String &outString )
    {
        assert( dynamic_cast<const HlmsUnlitDatablock *>( datablock ) );
        const HlmsUnlitDatablock *unlitDatablock = static_cast<const HlmsUnlitDatablock *>( datablock );

        ColourValue value = unlitDatablock->getColour();
        if( unlitDatablock->hasColour() && value != ColourValue::White )
        {
            outString += ",\n\t\t\t\"diffuse\" : ";
            HlmsJson::toStr( value, outString );
        }

        for( uint8 i = 0; i < NUM_UNLIT_TEXTURE_TYPES; ++i )
        {
            if( unlitDatablock->getTexture( i ) )
            {
                char tmpBuffer[64];
                LwString blockName( LwString::FromEmptyPointer( tmpBuffer, sizeof( tmpBuffer ) ) );
                blockName.a( "diffuse_map", i );
                saveTexture( blockName.c_str(), i, unlitDatablock, outString );
            }
        }
    }
    //-----------------------------------------------------------------------------------
    void HlmsJsonUnlit::collectSamplerblocks( const HlmsDatablock *datablock,
                                              set<const HlmsSamplerblock *>::type &outSamplerblocks )
    {
        assert( dynamic_cast<const HlmsUnlitDatablock *>( datablock ) );
        const HlmsUnlitDatablock *unlitDatablock = static_cast<const HlmsUnlitDatablock *>( datablock );

        for( uint8 i = 0; i < NUM_UNLIT_TEXTURE_TYPES; ++i )
        {
            const HlmsSamplerblock *samplerblock = unlitDatablock->getSamplerblock( i );
            if( samplerblock )
                outSamplerblocks.insert( samplerblock );
        }
    }
}  // namespace Ogre

#endif
