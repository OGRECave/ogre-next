/*
-----------------------------------------------------------------------------
This source file is part of OGRE-Next
    (Object-oriented Graphics Rendering Engine)
For the latest info, see http://www.ogre3d.org/

Copyright (c) 2000-present Torus Knot Software Ltd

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

#include "OgreVulkanQueue.h"

#include "OgreVulkanDevice.h"
#include "OgreVulkanMappings.h"
#include "OgreVulkanRenderSystem.h"
#include "OgreVulkanTextureGpu.h"
#include "OgreVulkanWindow.h"
#include "Vao/OgreVulkanVaoManager.h"

#include "OgreException.h"
#include "OgrePixelFormatGpuUtils.h"
#include "OgreStringConverter.h"

#include "OgreVulkanUtils.h"

#include "vulkan/vulkan_core.h"

#define TODO_findRealPresentQueue
#define TODO_we_assume_has_stencil

namespace Ogre
{
    VulkanQueue::VulkanQueue() :
        mDevice( 0 ),
        mFamily( NumQueueFamilies ),
        mFamilyIdx( 0u ),
        mQueueIdx( 0u ),
        mQueue( 0 ),
        mOwnerDevice( 0 ),
        mCurrentCmdBuffer( 0 ),
        mVaoManager( 0 ),
        mRenderSystem( 0 ),
        mCurrentFence( 0 ),
        mCurrentFenceRefCount( 0u ),
        mEncoderState( EncoderClosed ),
        mCopyEndReadSrcBufferFlags( 0 ),
        mCopyEndReadDstBufferFlags( 0 ),
        mCopyEndReadDstTextureFlags( 0 ),
        mCopyStartWriteSrcBufferFlags( 0 )
    {
    }
    //-------------------------------------------------------------------------
    VulkanQueue::~VulkanQueue() { destroy(); }
    //-------------------------------------------------------------------------
    void VulkanQueue::destroy()
    {
        if( mDevice )
        {
            vkDeviceWaitIdle( mDevice );  // intentionally ignore result in destroy()

            mWindowsPendingSwap.clear();

            for( PerFrameData &perFrameData : mPerFrameData )
            {
                for( VkFence fence : perFrameData.mProtectingFences )
                    vkDestroyFence( mDevice, fence, 0 );
                perFrameData.mProtectingFences.clear();

                vkDestroyCommandPool( mDevice, perFrameData.mCmdPool, 0 );
                perFrameData.mCommands.clear();
                perFrameData.mCurrentCmdIdx = 0;
            }

            for( RefCountedFenceMap::value_type &elem : mRefCountedFences )
            {
                // If recycleAfterRelease == false, then they were destroyed with mProtectingFences
                if( elem.second.recycleAfterRelease )
                    vkDestroyFence( mDevice, elem.first, 0 );
            }
            mRefCountedFences.clear();

            for( VkFence fence : mAvailableFences )
                vkDestroyFence( mDevice, fence, 0 );
            mAvailableFences.clear();

            for( VkSemaphore sem : mGpuSignalSemaphForCurrCmdBuff )
                vkDestroySemaphore( mDevice, sem, 0 );
            mGpuSignalSemaphForCurrCmdBuff.clear();

            // Drop a submission that a throw (e.g. device lost) left half built, or the first
            // submit on a re-created device would pass handles of this one. The wait semaphores
            // are owned by the VaoManager.
            if( mCurrentFence )
            {
                vkDestroyFence( mDevice, mCurrentFence, 0 );
                // Still acquired: keep the entry so that releaseFence() finds it, but never
                // recycle the destroyed handle
                if( mCurrentFenceRefCount > 0u )
                    mRefCountedFences[mCurrentFence] = RefCountedFence( mCurrentFenceRefCount );
                mCurrentFence = 0;
            }
            mCurrentFenceRefCount = 0u;
            mPendingCmds.clear();
            mCurrentCmdBuffer = 0;
            mGpuWaitSemaphForCurrCmdBuff.clear();
            mGpuWaitFlags.clear();
            mEncoderState = EncoderClosed;

            mDevice = 0;
        }
    }
    //-------------------------------------------------------------------------
    VkFence VulkanQueue::getFence()
    {
        VkFence retVal;
        if( !mAvailableFences.empty() )
        {
            retVal = mAvailableFences.back();
            mAvailableFences.pop_back();
        }
        else
        {
            VkFenceCreateInfo fenceCi;
            makeVkStruct( fenceCi, VK_STRUCTURE_TYPE_FENCE_CREATE_INFO );
            VkResult result = vkCreateFence( mDevice, &fenceCi, 0, &retVal );
            checkVkResult( mOwnerDevice, result, "vkCreateFence" );
        }
        return retVal;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::recycleFences( FastArray<VkFence> &fences )
    {
        const size_t oldNumAvailableFences = mAvailableFences.size();

        FastArray<VkFence>::const_iterator itor = fences.begin();
        FastArray<VkFence>::const_iterator endt = fences.end();

        while( itor != endt )
        {
            // We can only put this fence back into mAvailableFences (for recycle)
            // if there's no external reference holding onto it
            RefCountedFenceMap::iterator itAcquired = mRefCountedFences.find( *itor );
            if( itAcquired == mRefCountedFences.end() )
            {
                // There are no external references. Put back to mAvailableFences
                mAvailableFences.push_back( *itor );
            }
            else
            {
                // We can't do it. External code still depends on this fence.
                // releaseFence will recycle it later
                OGRE_ASSERT_LOW( itAcquired->second.refCount > 0u );
                OGRE_ASSERT_LOW( !itAcquired->second.recycleAfterRelease );
                itAcquired->second.recycleAfterRelease = true;
            }

            ++itor;
        }
        fences.clear();

        // Reset the recycled fences so they can be used again
        const uint32 numFencesToReset = (uint32)( mAvailableFences.size() - oldNumAvailableFences );
        if( numFencesToReset > 0u )
        {
            VkResult result =
                vkResetFences( mDevice, numFencesToReset, &mAvailableFences[oldNumAvailableFences] );
            checkVkResult( mOwnerDevice, result, "vkResetFences" );
        }
    }
    //-------------------------------------------------------------------------
    inline VkFence VulkanQueue::getCurrentFence()
    {
        if( mCurrentFence == 0 )
        {
            mCurrentFence = getFence();
            OGRE_ASSERT_LOW( mCurrentFenceRefCount == 0u );
        }
        return mCurrentFence;
    }
    //-------------------------------------------------------------------------
    VkCommandBuffer VulkanQueue::getCmdBuffer( size_t currFrame )
    {
        PerFrameData &frameData = mPerFrameData[currFrame];

        if( frameData.mCurrentCmdIdx >= frameData.mCommands.size() )
        {
            VkCommandBuffer cmdBuffer;

            VkCommandBufferAllocateInfo allocateInfo;
            makeVkStruct( allocateInfo, VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO );
            allocateInfo.commandPool = frameData.mCmdPool;
            allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocateInfo.commandBufferCount = 1u;
            VkResult result = vkAllocateCommandBuffers( mDevice, &allocateInfo, &cmdBuffer );
            checkVkResult( mOwnerDevice, result, "vkAllocateCommandBuffers" );

            frameData.mCommands.push_back( cmdBuffer );
        }
        else if( frameData.mCurrentCmdIdx == 0u )
        {
            VkResult result = vkResetCommandPool( mDevice, frameData.mCmdPool, 0 );
            checkVkResult( mOwnerDevice, result, "vkResetCommandPool" );
        }

        return frameData.mCommands[frameData.mCurrentCmdIdx++];
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::setQueueData( VulkanDevice *owner, QueueFamily family, uint32 familyIdx,
                                    uint32 queueIdx )
    {
        mOwnerDevice = owner;
        mFamily = family;
        mFamilyIdx = familyIdx;
        mQueueIdx = queueIdx;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::setExternalQueue( VulkanDevice *owner, QueueFamily family, VkQueue queue )
    {
        mOwnerDevice = owner;
        mFamily = family;
        mQueue = queue;
        mFamilyIdx = std::numeric_limits<uint32>::max();
        mQueueIdx = std::numeric_limits<uint32>::max();

        // Find out the family index
        uint32 familyIdx = 0u;
        FastArray<VkQueueFamilyProperties>::const_iterator itor = owner->mQueueProps.begin();
        FastArray<VkQueueFamilyProperties>::const_iterator endt = owner->mQueueProps.end();

        while( itor != endt && mFamilyIdx == std::numeric_limits<uint32>::max() )
        {
            if( ( itor->queueFlags & VK_QUEUE_GRAPHICS_BIT && family == Graphics ) ||
                ( itor->queueFlags & VK_QUEUE_COMPUTE_BIT && family == Compute ) )
            {
                const uint32 queueCount = itor->queueCount;
                for( uint32_t i = 0u; i < queueCount && mFamilyIdx == std::numeric_limits<uint32>::max();
                     ++i )
                {
                    VkQueue tmpQueue = 0;
                    vkGetDeviceQueue( owner->mDevice, familyIdx, i, &tmpQueue );
                    if( tmpQueue == queue )
                    {
                        mFamilyIdx = familyIdx;
                        mQueueIdx = i;
                    }
                }
            }
            ++familyIdx;
            ++itor;
        }

        if( mFamilyIdx == std::numeric_limits<uint32>::max() )
        {
            OGRE_EXCEPT( Exception::ERR_INVALIDPARAMS,
                         "Externally provided VkQueue: Could not find its Family Index",
                         "VulkanQueue::setExternalQueue" );
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::init( VkDevice device, VkQueue queue, VulkanRenderSystem *renderSystem )
    {
        mDevice = device;
        mQueue = queue;
        mVaoManager = static_cast<VulkanVaoManager *>( renderSystem->getVaoManager() );
        mRenderSystem = renderSystem;

        const size_t maxNumFrames = mVaoManager->getDynamicBufferMultiplier();

        VkDeviceQueueCreateInfo queueCreateInfo;
        makeVkStruct( queueCreateInfo, VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO );

        // Create at least maxNumFrames fences, though we may need more
        mAvailableFences.resize( maxNumFrames );

        VkFenceCreateInfo fenceCi;
        makeVkStruct( fenceCi, VK_STRUCTURE_TYPE_FENCE_CREATE_INFO );
        for( size_t i = 0; i < maxNumFrames; ++i )
        {
            VkResult result = vkCreateFence( mDevice, &fenceCi, 0, &mAvailableFences[i] );
            checkVkResult( mOwnerDevice, result, "vkCreateFence" );
        }

        // Create one cmd pool per thread (assume single threaded for now)
        mPerFrameData.resize( maxNumFrames );
        VkCommandPoolCreateInfo cmdPoolCreateInfo;
        makeVkStruct( cmdPoolCreateInfo, VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO );
        cmdPoolCreateInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        cmdPoolCreateInfo.queueFamilyIndex = mFamilyIdx;

        for( size_t i = 0; i < maxNumFrames; ++i )
        {
            VkResult result =
                vkCreateCommandPool( mDevice, &cmdPoolCreateInfo, 0, &mPerFrameData[i].mCmdPool );
            checkVkResult( mOwnerDevice, result, "vkCreateCommandPool" );
        }

        newCommandBuffer();
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::newCommandBuffer()
    {
        const size_t currFrame = mVaoManager->waitForTailFrameToFinish();
        mCurrentCmdBuffer = getCmdBuffer( currFrame );

        VkCommandBufferBeginInfo beginInfo;
        makeVkStruct( beginInfo, VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO );
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkResult result = vkBeginCommandBuffer( mCurrentCmdBuffer, &beginInfo );
        checkVkResult( mOwnerDevice, result, "vkBeginCommandBuffer" );
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::endCommandBuffer()
    {
        if( mCurrentCmdBuffer )
        {
            endAllEncoders();

            VkResult result = vkEndCommandBuffer( mCurrentCmdBuffer );
            checkVkResult( mOwnerDevice, result, "vkEndCommandBuffer" );

            mPendingCmds.push_back( mCurrentCmdBuffer );
            mCurrentCmdBuffer = 0;
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::getGraphicsEncoder()
    {
        if( mEncoderState != EncoderGraphicsOpen )
        {
            endCopyEncoder();
            endComputeEncoder();

            mEncoderState = EncoderGraphicsOpen;
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::getComputeEncoder()
    {
        if( mEncoderState != EncoderComputeOpen )
        {
            endRenderEncoder();
            endCopyEncoder();

            mEncoderState = EncoderComputeOpen;
        }
    }
    //-------------------------------------------------------------------------
    VkPipelineStageFlags VulkanQueue::deriveStageFromBufferAccessFlags( VkAccessFlags accessFlags )
    {
        VkPipelineStageFlags stage = 0;
        if( accessFlags & VK_ACCESS_INDIRECT_COMMAND_READ_BIT )
            stage |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        if( accessFlags & ( VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT ) )
        {
            stage |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        }
        if( accessFlags &
            ( VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT ) )
        {
            stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                     VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
                     VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
                     VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
        if( accessFlags & ( VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT ) )
        {
            stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        }

        return stage;
    }
    //-------------------------------------------------------------------------
    VkPipelineStageFlags VulkanQueue::deriveStageFromTextureAccessFlags( VkAccessFlags accessFlags )
    {
        VkPipelineStageFlags stage = 0;
        if( accessFlags & ( VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT ) )
        {
            stage |=
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        }
        if( accessFlags &
            ( VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT ) )
        {
            stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        }
        if( accessFlags & ( VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT ) )
        {
            stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                     VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
                     VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
                     VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
        if( accessFlags & ( VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT ) )
        {
            stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        if( accessFlags & VK_ACCESS_INPUT_ATTACHMENT_READ_BIT )
            stage |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;

        return stage;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::insertRestoreBarrier( VulkanTextureGpu *vkTexture,
                                            const VkImageLayout newTransferLayout )
    {
        const VkImageLayout oldLayout = vkTexture->mCurrLayout;

        const VkImageLayout otherTransferLayout =
            newTransferLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        const VkAccessFlags accessFlags = newTransferLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                              ? VK_ACCESS_TRANSFER_READ_BIT
                                              : VK_ACCESS_TRANSFER_WRITE_BIT;

        if( oldLayout == newTransferLayout )
        {
            // Nothing to do. A restore barrier has already been inserted
            // If the assert fails, then the texture transitioned
            // to this layout without us knowing
            OGRE_ASSERT_HIGH( std::find( mImageMemBarrierPtrs.begin(), mImageMemBarrierPtrs.end(),
                                         vkTexture ) != mImageMemBarrierPtrs.end() &&
                              "Only this class should set VK_IMAGE_LAYOUT_TRANSFER_*_OPTIMAL" );
        }
        else if( oldLayout == otherTransferLayout )
        {
            // A restore barrier has already been inserted, but it needs modification
            FastArray<TextureGpu *>::iterator itor =
                std::find( mImageMemBarrierPtrs.begin(), mImageMemBarrierPtrs.end(), vkTexture );

            // If the assert fails, then the texture transitioned
            // to this layout without us knowing
            OGRE_ASSERT_LOW( itor != mImageMemBarrierPtrs.end() &&
                             "Only this class should set VK_IMAGE_LAYOUT_TRANSFER_*_OPTIMAL" );

            const size_t idx = (size_t)( itor - mImageMemBarrierPtrs.begin() );
            VkImageMemoryBarrier &imageMemBarrier = *( mImageMemBarriers.begin() + idx );
            imageMemBarrier.srcAccessMask = accessFlags & c_srcValidAccessFlags;
            imageMemBarrier.oldLayout = newTransferLayout;
        }
        else
        {
            // First time we see this texture
            VkImageMemoryBarrier imageMemBarrier = vkTexture->getImageMemoryBarrier();
            imageMemBarrier.srcAccessMask = accessFlags & c_srcValidAccessFlags;
            imageMemBarrier.dstAccessMask = VulkanMappings::get( vkTexture );
            if( newTransferLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL )
            {
                // We need to block subsequent stages from writing to this texture
                // until we're done copying from it (but they can read)
                imageMemBarrier.dstAccessMask &= (VkAccessFlags)~VK_ACCESS_SHADER_READ_BIT;
                mCopyEndReadDstTextureFlags |= imageMemBarrier.dstAccessMask;
            }

            imageMemBarrier.oldLayout = newTransferLayout;
            imageMemBarrier.newLayout = vkTexture->mNextLayout;
            OGRE_ASSERT_LOW( imageMemBarrier.newLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
                             imageMemBarrier.newLayout != VK_IMAGE_LAYOUT_PREINITIALIZED );

            if( imageMemBarrier.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                imageMemBarrier.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
                imageMemBarrier.newLayout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
                imageMemBarrier.newLayout == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL )
            {
                // We know for certain it won't be used for shader access.
                // Validation Layers may(*) complain the flag is incompatible with
                // VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT & co. Strip it.
                //
                // (*) It "may" (not "will") because if dstStage in endCopyEncoder() ends up including
                // VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT for other reasons, then the flag
                // combination is valid. However there's a chance it won't (e.g. Refractions sample
                // using texture_copy pass triggers this).
                imageMemBarrier.dstAccessMask &= (VkAccessFlags)~VK_ACCESS_SHADER_READ_BIT;
            }

            mImageMemBarriers.push_back( imageMemBarrier );
            mImageMemBarrierPtrs.push_back( vkTexture );
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::prepareForUpload( const BufferPacked *buffer, TextureGpu *texture,
                                        CopyEncTransitionMode::CopyEncTransitionMode transitionMode )
    {
        VkAccessFlags bufferAccessFlags = 0;

        if( buffer )
        {
            BufferPackedDownloadMap::iterator it = mCopyDownloadBuffers.find( buffer );

            if( it == mCopyDownloadBuffers.end() )
                bufferAccessFlags = VulkanMappings::get( buffer->getBufferPackedType() );
            else
            {
                if( !it->second )
                {
                    // bufferAccessFlags = VK_ACCESS_TRANSFER_WRITE_BIT;
                    // We assume consecutive writes means we're writing to non-overlapping areas
                    // Do not wait for previous transfers.
                    bufferAccessFlags = 0;
                }
                else
                    bufferAccessFlags = VK_ACCESS_TRANSFER_READ_BIT;
            }

            mCopyDownloadBuffers[buffer] = false;

            mCopyEndReadSrcBufferFlags |= VK_ACCESS_TRANSFER_WRITE_BIT;
        }

        OGRE_ASSERT_HIGH( !texture || dynamic_cast<VulkanTextureGpu *>( texture ) );
        VulkanTextureGpu *vkTexture = static_cast<VulkanTextureGpu *>( texture );

        VkAccessFlags texAccessFlags = 0;

        if( texture )
        {
            TextureGpuDownloadMap::iterator it = mCopyDownloadTextures.find( vkTexture );

            if( vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_UNDEFINED )
            {
                // This texture must just have been created
                texAccessFlags = 0;
            }
            else if( it == mCopyDownloadTextures.end() )
            {
                if( transitionMode == CopyEncTransitionMode::Auto &&
                    ( vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                      vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ) )
                {
                    OGRE_EXCEPT( Exception::ERR_INVALID_STATE,
                                 "Texture " + vkTexture->getNameStr() +
                                     " is already in CopySrc or CopyDst layout, externally set. Perhaps "
                                     "you need to call RenderSystem::endCopyEncoder or use a different "
                                     "CopyEncTransitionMode",
                                 "VulkanQueue::prepareForUpload" );
                }
                else if( transitionMode != CopyEncTransitionMode::Auto &&
                         vkTexture->mCurrLayout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL )
                {
                    OGRE_EXCEPT( Exception::ERR_INVALID_STATE,
                                 "Texture " + vkTexture->getNameStr() +
                                     " is expected to be in CopyDst layout. "
                                     "CopyEncTransitionMode promised that.",
                                 "VulkanQueue::prepareForUpload" );
                }

                if( transitionMode == CopyEncTransitionMode::Auto )
                    texAccessFlags = VulkanMappings::get( texture );
            }
            else
            {
                if( transitionMode != CopyEncTransitionMode::Auto )
                {
                    OGRE_EXCEPT( Exception::ERR_INVALID_STATE,
                                 "Texture " + vkTexture->getNameStr() +
                                     " was already managed by Copy Encoder but CopyEncTransitionMode "
                                     "says otherwise",
                                 "VulkanQueue::prepareForUpload" );
                }

                if( !it->second )
                {
                    OGRE_ASSERT_MEDIUM( vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
                    // texAccessFlags = VK_ACCESS_TRANSFER_WRITE_BIT;
                    // We assume consecutive writes means we're writing to non-overlapping areas
                    // Do not wait for previous transfers.
                    texAccessFlags = 0;
                }
                else
                {
                    OGRE_ASSERT_MEDIUM( vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL );
                    texAccessFlags = VK_ACCESS_TRANSFER_READ_BIT;
                }
            }

            if( transitionMode == CopyEncTransitionMode::Auto )
            {
                // We need to block subsequent stages from accessing this texture at all
                // until we're done copying into it
                mCopyEndReadDstTextureFlags |= VulkanMappings::get( texture );
            }

            if( transitionMode != CopyEncTransitionMode::AlreadyInLayoutThenManual )
                mCopyDownloadTextures[vkTexture] = false;
        }

        // One buffer barrier is enough for all buffers.
        // Unless we already issued a transfer to this same buffer
        const bool bNeedsBufferBarrier =
            ( bufferAccessFlags &&
              ( mCopyEndReadDstBufferFlags & bufferAccessFlags ) != bufferAccessFlags ) ||
            ( bufferAccessFlags & ( VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT ) );

        const bool bNeedsTexTransition =
            vkTexture && vkTexture->mCurrLayout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

        mCopyEndReadDstBufferFlags |= bufferAccessFlags;

        // Trigger the barrier if we actually have to wait.
        // And only if we haven't issued this barrier already
        if( bNeedsBufferBarrier || bNeedsTexTransition )
        {
            VkPipelineStageFlags srcStage = 0;

            uint32 numMemBarriers = 0u;
            VkMemoryBarrier memBarrier;
            if( bNeedsBufferBarrier )
            {
                // GPU must stop using this buffer before we can write into it
                makeVkStruct( memBarrier, VK_STRUCTURE_TYPE_MEMORY_BARRIER );
                memBarrier.srcAccessMask = bufferAccessFlags & c_srcValidAccessFlags;
                memBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

                srcStage |= deriveStageFromBufferAccessFlags( bufferAccessFlags );
                numMemBarriers = 1u;
            }

            uint32 numImageMemBarriers = 0u;
            VkImageMemoryBarrier imageMemBarrier;
            if( bNeedsTexTransition )
            {
                // GPU must stop using this texture before we can write into it
                // Also we need to do a transition
                imageMemBarrier = vkTexture->getImageMemoryBarrier();
                imageMemBarrier.srcAccessMask = texAccessFlags & c_srcValidAccessFlags;
                imageMemBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                imageMemBarrier.oldLayout = vkTexture->mCurrLayout;
                imageMemBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

                if( texAccessFlags == 0u )
                {
                    if( bufferAccessFlags == 0u )
                    {
                        // Wait for nothing. We're only issuing a barrier
                        // because of the texture transition
                        srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                    }
                }
                else
                {
                    srcStage |= deriveStageFromTextureAccessFlags( texAccessFlags );
                }

                insertRestoreBarrier( vkTexture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );

                vkTexture->mCurrLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                numImageMemBarriers = 1u;
            }

            // Wait until earlier render, compute and transfers are done so we can copy what
            // they wrote (unless we're only here for a texture transition)
            vkCmdPipelineBarrier( getCurrentCmdBuffer(), srcStage & mOwnerDevice->mSupportedStages,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, numMemBarriers, &memBarrier, 0u, 0,
                                  numImageMemBarriers, &imageMemBarrier );
        }

        if( !bNeedsTexTransition && vkTexture &&
            transitionMode == CopyEncTransitionMode::AlreadyInLayoutThenAuto )
        {
            // insertRestoreBarrier wants to restore to the current layout after we're
            // done, but we're already in SRC/DST layout. We want to go to default layout
            // once we're done.
            const VkImageLayout currLayout = vkTexture->mCurrLayout;
            vkTexture->mCurrLayout =
                VulkanMappings::get( ResourceLayout::CopyEncoderManaged, vkTexture );
            insertRestoreBarrier( vkTexture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
            vkTexture->mCurrLayout = currLayout;
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::prepareForDownload( const BufferPacked *buffer, TextureGpu *texture,
                                          CopyEncTransitionMode::CopyEncTransitionMode transitionMode )
    {
        VkAccessFlags bufferAccessFlags = 0;
        VkPipelineStageFlags srcStage = 0;

        // Evaluate the stages which blocks us before we can begin our transfer
        if( buffer )
        {
            BufferPackedDownloadMap::iterator it = mCopyDownloadBuffers.find( buffer );

            if( it == mCopyDownloadBuffers.end() )
            {
                if( buffer->getBufferPackedType() == BP_TYPE_UAV )
                {
                    bufferAccessFlags = VK_ACCESS_SHADER_WRITE_BIT;
                    srcStage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
                                VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
                                VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                }
                // else
                //{
                // If the buffer is not BT_TYPE_UAV, the GPU won't modify these buffers,
                // we can start downloading right away without waiting
                //}
            }
            else
            {
                if( !it->second )
                {
                    bufferAccessFlags = VK_ACCESS_TRANSFER_WRITE_BIT;
                    srcStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                }
                else
                    bufferAccessFlags = 0;  // Consecutive reads don't require waiting
            }

            mCopyDownloadBuffers[buffer] = true;

            mCopyEndReadSrcBufferFlags |= VK_ACCESS_TRANSFER_READ_BIT;
        }

        OGRE_ASSERT_HIGH( !texture || dynamic_cast<VulkanTextureGpu *>( texture ) );
        VulkanTextureGpu *vkTexture = static_cast<VulkanTextureGpu *>( texture );

        VkAccessFlags texAccessFlags = 0;

        if( texture )
        {
            TextureGpuDownloadMap::iterator it = mCopyDownloadTextures.find( vkTexture );

            if( it == mCopyDownloadTextures.end() )
            {
                if( transitionMode == CopyEncTransitionMode::Auto &&
                    ( vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                      vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ) )
                {
                    OGRE_EXCEPT( Exception::ERR_INVALID_STATE,
                                 "Texture " + vkTexture->getNameStr() +
                                     " is already in CopySrc or CopyDst layout, externally set. Perhaps "
                                     "you need to call RenderSystem::endCopyEncoder or use a different "
                                     "CopyEncTransitionMode",
                                 "VulkanQueue::prepareForDownload" );
                }
                else if( transitionMode != CopyEncTransitionMode::Auto &&
                         vkTexture->mCurrLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL )
                {
                    OGRE_EXCEPT( Exception::ERR_INVALID_STATE,
                                 "Texture " + vkTexture->getNameStr() +
                                     " is expected to be in CopySrc layout. "
                                     "CopyEncTransitionMode promised that.",
                                 "VulkanQueue::prepareForDownload" );
                }

                if( transitionMode == CopyEncTransitionMode::Auto )
                {
                    if( texture->isUav() )
                    {
                        texAccessFlags |= VK_ACCESS_SHADER_WRITE_BIT;
                        srcStage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                    VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT |
                                    VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT |
                                    VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                    }

                    if( texture->isRenderToTexture() )
                    {
                        if( !PixelFormatGpuUtils::isDepth( texture->getPixelFormat() ) )
                        {
                            texAccessFlags |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                            srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                        }
                        else
                        {
                            texAccessFlags |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                            srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                        }
                    }
                }
            }
            else
            {
                if( transitionMode != CopyEncTransitionMode::Auto )
                {
                    OGRE_EXCEPT( Exception::ERR_INVALID_STATE,
                                 "Texture " + vkTexture->getNameStr() +
                                     " was already managed by Copy Encoder but CopyEncTransitionMode "
                                     "says otherwise",
                                 "VulkanQueue::prepareForDownload" );
                }

                if( !it->second )
                {
                    OGRE_ASSERT_MEDIUM( vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
                    texAccessFlags = VK_ACCESS_TRANSFER_WRITE_BIT;
                    srcStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                }
                else
                {
                    OGRE_ASSERT_MEDIUM( vkTexture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL );
                    texAccessFlags = 0;  // Consecutive reads don't require waiting
                }
            }

            if( transitionMode != CopyEncTransitionMode::AlreadyInLayoutThenManual )
                mCopyDownloadTextures[vkTexture] = true;
        }

        // One buffer barrier is enough for all buffers.
        // Unless we already issued a transfer to this same buffer
        const bool bNeedsBufferBarrier =
            ( bufferAccessFlags &&
              ( mCopyStartWriteSrcBufferFlags & bufferAccessFlags ) != bufferAccessFlags ) ||
            ( bufferAccessFlags & ( VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT ) );

        mCopyStartWriteSrcBufferFlags |= bufferAccessFlags;

        const bool bNeedsTexTransition =
            vkTexture && vkTexture->mCurrLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        // Trigger the barrier if we actually have to wait.
        // And only if we haven't issued this barrier already
        if( bNeedsBufferBarrier || bNeedsTexTransition )
        {
            uint32 numMemBarriers = 0u;
            VkMemoryBarrier memBarrier;
            if( bNeedsBufferBarrier )
            {
                makeVkStruct( memBarrier, VK_STRUCTURE_TYPE_MEMORY_BARRIER );
                memBarrier.srcAccessMask = bufferAccessFlags & c_srcValidAccessFlags;
                memBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                numMemBarriers = 1u;
            }

            uint32 numImageMemBarriers = 0u;
            VkImageMemoryBarrier imageMemBarrier;
            if( bNeedsTexTransition )
            {
                imageMemBarrier = vkTexture->getImageMemoryBarrier();
                imageMemBarrier.srcAccessMask = texAccessFlags & c_srcValidAccessFlags;
                imageMemBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                imageMemBarrier.oldLayout = vkTexture->mCurrLayout;
                imageMemBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

                insertRestoreBarrier( vkTexture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL );

                vkTexture->mCurrLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                numImageMemBarriers = 1u;

                if( !srcStage )
                {
                    // If we're here the texture is read-only and we only
                    // need the barrier to perform a layout transition
                    srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                }
            }

            // Wait until earlier render, compute and transfers are done so we can copy what
            // they wrote (unless we're only here for a texture transition)
            vkCmdPipelineBarrier( getCurrentCmdBuffer(), srcStage & mOwnerDevice->mSupportedStages,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, numMemBarriers, &memBarrier, 0u, 0,
                                  numImageMemBarriers, &imageMemBarrier );
        }

        if( !bNeedsTexTransition && vkTexture &&
            transitionMode == CopyEncTransitionMode::AlreadyInLayoutThenAuto )
        {
            // insertRestoreBarrier wants to restore to the current layout after we're
            // done, but we're already in SRC/DST layout. We want to go to default layout
            // once we're done.
            const VkImageLayout currLayout = vkTexture->mCurrLayout;
            vkTexture->mCurrLayout =
                VulkanMappings::get( ResourceLayout::CopyEncoderManaged, vkTexture );
            insertRestoreBarrier( vkTexture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL );
            vkTexture->mCurrLayout = currLayout;
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::getCopyEncoder( const BufferPacked *buffer, TextureGpu *texture,
                                      const bool bDownload,
                                      CopyEncTransitionMode::CopyEncTransitionMode transitionMode )
    {
        if( mEncoderState != EncoderCopyOpen )
        {
            endRenderEncoder();
            endComputeEncoder();

            mEncoderState = EncoderCopyOpen;

            // Submission guarantees the host write being complete, as per
            // khronos.org/registry/vulkan/specs/1.0/html/vkspec.html#synchronization-submission-host-writes
            // So no need for a barrier before the transfer
            //
            // The only exception is when writing from CPU to GPU when a command that uses that region
            // has already been submitted via vkQueueSubmit (and you're using vkCmdWaitEvents to wait
            // for the CPU to write the data and give ok to the GPU).
            // Which Ogre does not do (too complex to get right).
        }

        if( texture && ( texture->isRenderToTexture() || texture->isUav() ) &&
            transitionMode != CopyEncTransitionMode::AlreadyInLayoutThenManual )
        {
            BarrierSolver &solver = mRenderSystem->getBarrierSolver();
            solver.assumeTransition( texture, ResourceLayout::CopyEncoderManaged,
                                     ResourceAccess::Undefined, 0u );
        }

        if( bDownload )
            prepareForDownload( buffer, texture, transitionMode );
        else
            prepareForUpload( buffer, texture, transitionMode );

        OGRE_ASSERT_MEDIUM( ( mCopyEndReadDstBufferFlags || !mImageMemBarrierPtrs.empty() ) ||
                            ( mCopyDownloadTextures.empty() && !mCopyEndReadDstBufferFlags &&
                              mImageMemBarrierPtrs.empty() ) );
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::getCopyEncoderAsyncTextureTicketUpload()
    {
        if( mEncoderState != EncoderCopyOpen )
        {
            endRenderEncoder();
            endComputeEncoder();

            mEncoderState = EncoderCopyOpen;
        }

        mCopyEndReadDstBufferFlags |= VK_ACCESS_TRANSFER_READ_BIT;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::getCopyEncoderV1Buffer( const bool bDownload )
    {
        if( mEncoderState != EncoderCopyOpen )
        {
            endRenderEncoder();
            endComputeEncoder();

            mEncoderState = EncoderCopyOpen;
        }

        if( !bDownload )
        {
            // V1 buffers are only used for vertex and index buffers
            // We assume v1 buffers don't try to write then read (or read then write) in a row
            const VkAccessFlags bufferAccessFlags =
                VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;

            if( ( mCopyEndReadDstBufferFlags & bufferAccessFlags ) != bufferAccessFlags )
            {
                uint32 numMemBarriers = 0u;
                VkMemoryBarrier memBarrier;
                makeVkStruct( memBarrier, VK_STRUCTURE_TYPE_MEMORY_BARRIER );
                memBarrier.srcAccessMask = bufferAccessFlags & c_srcValidAccessFlags;
                memBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                numMemBarriers = 1u;

                // GPU must stop using this buffer before we can write into it
                vkCmdPipelineBarrier( getCurrentCmdBuffer(), VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                                      VK_PIPELINE_STAGE_TRANSFER_BIT, 0, numMemBarriers, &memBarrier, 0u,
                                      0, 0u, 0 );
            }

            mCopyEndReadDstBufferFlags |= bufferAccessFlags;
            mCopyEndReadSrcBufferFlags |= VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        else
        {
            mCopyEndReadSrcBufferFlags |= VK_ACCESS_TRANSFER_READ_BIT;
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::endCopyEncoder()
    {
        if( mEncoderState != EncoderCopyOpen )
            return;

        if( mCopyEndReadDstBufferFlags || !mImageMemBarrierPtrs.empty() )
        {
            VkPipelineStageFlags dstStage = 0;

            uint32 numMemBarriers = 0u;
            VkMemoryBarrier memBarrier;
            if( mCopyEndReadDstBufferFlags )
            {
                makeVkStruct( memBarrier, VK_STRUCTURE_TYPE_MEMORY_BARRIER );
                memBarrier.srcAccessMask = mCopyEndReadSrcBufferFlags & c_srcValidAccessFlags;
                memBarrier.dstAccessMask = mCopyEndReadDstBufferFlags;

                // Evaluate the stages we can unblock when our transfers are done
                dstStage |= deriveStageFromBufferAccessFlags( memBarrier.dstAccessMask );
                numMemBarriers = 1u;
            }

            dstStage |= deriveStageFromTextureAccessFlags( mCopyEndReadDstTextureFlags );

            if( dstStage == 0u )
            {
                // Nothing needs to wait for us. Can happen if all we're
                // doing is copying from read-only textures (rare)
                dstStage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;

#if OGRE_DEBUG_MODE >= OGRE_DEBUG_MEDIUM
                FastArray<TextureGpu *>::const_iterator itor = mImageMemBarrierPtrs.begin();
                FastArray<TextureGpu *>::const_iterator endt = mImageMemBarrierPtrs.end();

                while( itor != endt )
                {
                    OGRE_ASSERT_MEDIUM( !( *itor )->isRenderToTexture() && !( *itor )->isUav() &&
                                        "endCopyEncoder says nothing will wait on this texture(s) but "
                                        "we don't know if a subsequent stage will write to it" );
                    ++itor;
                }
#endif
            }

            // Wait until earlier render, compute and transfers are done
            // Block render, compute and transfers until we're done
            vkCmdPipelineBarrier( getCurrentCmdBuffer(), VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  dstStage & mOwnerDevice->mSupportedStages, 0, numMemBarriers,
                                  &memBarrier, 0u, 0, static_cast<uint32_t>( mImageMemBarriers.size() ),
                                  mImageMemBarriers.begin() );

            mImageMemBarriers.clear();
            mImageMemBarrierPtrs.clear();

            BarrierSolver &solver = mRenderSystem->getBarrierSolver();
            TextureGpuDownloadMap::const_iterator itor = mCopyDownloadTextures.begin();
            TextureGpuDownloadMap::const_iterator endt = mCopyDownloadTextures.end();

            while( itor != endt )
            {
                VulkanTextureGpu *texture = itor->first;
                texture->mCurrLayout = texture->mNextLayout;
                if( texture->isRenderToTexture() || texture->isUav() )
                {
                    solver.assumeTransition( itor->first, itor->first->getCurrentLayout(),
                                             ResourceAccess::Undefined, 0u );
                }
                ++itor;
            }
        }
        else
        {
            OGRE_ASSERT_LOW( mCopyDownloadTextures.empty() );
        }

        mCopyEndReadSrcBufferFlags = 0;
        mCopyEndReadDstBufferFlags = 0;
        mCopyEndReadDstTextureFlags = 0;
        mCopyStartWriteSrcBufferFlags = 0;

        mCopyDownloadTextures.clear();
        mCopyDownloadBuffers.clear();

        mEncoderState = EncoderClosed;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::endRenderEncoder( const bool endRenderPassDesc )
    {
        if( mEncoderState != EncoderGraphicsOpen )
            return;
        mRenderSystem->_notifyActiveEncoderEnded( endRenderPassDesc );
        mEncoderState = EncoderClosed;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::endComputeEncoder()
    {
        if( mEncoderState != EncoderComputeOpen )
            return;

        mEncoderState = EncoderClosed;
        mRenderSystem->_notifyActiveComputeEnded();
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::endAllEncoders( const bool endRenderPassDesc )
    {
        endCopyEncoder();
        endRenderEncoder( endRenderPassDesc );
        endComputeEncoder();
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::notifyTextureDestroyed( VulkanTextureGpu *texture )
    {
        if( mEncoderState == EncoderCopyOpen )
        {
            bool needsToFlush = false;
            bool mustRemoveFromBarrier = false;
            TextureGpuDownloadMap::const_iterator itor = mCopyDownloadTextures.find( texture );

            if( itor != mCopyDownloadTextures.end() )
            {
                needsToFlush = true;
                mustRemoveFromBarrier = true;
            }
            else
            {
                FastArray<TextureGpu *>::const_iterator it2 =
                    std::find( mImageMemBarrierPtrs.begin(), mImageMemBarrierPtrs.end(), texture );
                if( it2 != mImageMemBarrierPtrs.end() )
                    needsToFlush = true;
            }

            if( needsToFlush )
            {
                // If this asserts triggers, then the texture is probably being referenced
                // by something else doing anything on the texture and was interrupted
                // midway (since Ogre must ensure the texture ends in TRANSFER_SRC/DST_OPTIMAL
                // if the copy encoder is holding a reference.
                OGRE_ASSERT_LOW( texture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
                                 texture->mCurrLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL );
                endCopyEncoder();

                if( mustRemoveFromBarrier )
                {
                    // endCopyEncoder() just called solver.assumeTransition() on this texture
                    // but we're destroying the texture. Remove the dangling pointer.
                    BarrierSolver &solver = mRenderSystem->getBarrierSolver();
                    solver.textureDeleted( texture );
                }
            }
        }
    }
    //-------------------------------------------------------------------------
    VkFence VulkanQueue::acquireCurrentFence()
    {
        VkFence retVal = getCurrentFence();
        ++mCurrentFenceRefCount;
        return retVal;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::releaseFence( VkFence fence )
    {
        OGRE_ASSERT_LOW( fence );
        if( fence == mCurrentFence )
        {
            OGRE_ASSERT_MEDIUM( mRefCountedFences.find( fence ) == mRefCountedFences.end() );
            --mCurrentFenceRefCount;
        }
        else
        {
            RefCountedFenceMap::iterator itor = mRefCountedFences.find( fence );
            OGRE_ASSERT_LOW( itor != mRefCountedFences.end() );
            OGRE_ASSERT_LOW( itor->second.refCount > 0u );
            --itor->second.refCount;

            if( itor->second.refCount == 0u )
            {
                if( itor->second.recycleAfterRelease )
                {
                    VkResult result = vkResetFences( mDevice, 1u, &itor->first );
                    checkVkResult( mOwnerDevice, result, "vkResetFences" );
                    mAvailableFences.push_back( itor->first );
                }
                mRefCountedFences.erase( itor );
            }
        }
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::addWindowToWaitFor( VkSemaphore imageAcquisitionSemaph )
    {
        OGRE_ASSERT_MEDIUM( mFamily == Graphics );
        mGpuWaitFlags.push_back( VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT );
        mGpuWaitSemaphForCurrCmdBuff.push_back( imageAcquisitionSemaph );
    }
    //-------------------------------------------------------------------------
    bool VulkanQueue::isFenceFlushed( VkFence fence ) const
    {
        OGRE_ASSERT_MEDIUM( fence );
        return fence != mCurrentFence;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::_waitOnFrame( uint8 frameIdx )
    {
        FastArray<VkFence> &fences = mPerFrameData[frameIdx].mProtectingFences;

        if( !fences.empty() )
        {
            const uint32 numFences = static_cast<uint32>( fences.size() );
            VkResult result = vkWaitForFences( mDevice, numFences, &fences[0], VK_TRUE, UINT64_MAX );
            checkVkResult( mOwnerDevice, result, "vkWaitForFences" );
            recycleFences( fences );
        }
    }
    //-------------------------------------------------------------------------
    bool VulkanQueue::_isFrameFinished( uint8 frameIdx )
    {
        bool bIsFinished = true;
        FastArray<VkFence> &fences = mPerFrameData[frameIdx].mProtectingFences;

        if( !fences.empty() )
        {
            const uint32 numFences = static_cast<uint32>( fences.size() );
            VkResult result = vkWaitForFences( mDevice, numFences, &fences[0], VK_TRUE, 0u );
            if( result != VK_TIMEOUT )
            {
                checkVkResult( mOwnerDevice, result, "vkWaitForFences" );
                recycleFences( fences );
            }
            else
                bIsFinished = false;
        }

        return bIsFinished;
    }
    //-------------------------------------------------------------------------
    void VulkanQueue::commitAndNextCommandBuffer( SubmissionType::SubmissionType submissionType )
    {
        endCommandBuffer();

        mRenderSystem->flushPendingNonCoherentFlushes( submissionType );

        // We must reset all bindings or else after 3 (mDynamicBufferCurrentFrame) frames
        // there could be dangling API handles left hanging around indefinitely that
        // may be collected by RootLayouts that use more slots than they need
        if( submissionType >= SubmissionType::NewFrameIdx )
            mRenderSystem->resetAllBindings();

        if( mPendingCmds.empty() )
            return;

        VkSubmitInfo submitInfo;
        makeVkStruct( submitInfo, VK_STRUCTURE_TYPE_SUBMIT_INFO );

        if( !mGpuWaitSemaphForCurrCmdBuff.empty() )
        {
            // We need to wait on these semaphores so that rendering can
            // only happen start the swapchain is done presenting
            submitInfo.waitSemaphoreCount = static_cast<uint32>( mGpuWaitSemaphForCurrCmdBuff.size() );
            submitInfo.pWaitSemaphores = mGpuWaitSemaphForCurrCmdBuff.begin();
            submitInfo.pWaitDstStageMask = mGpuWaitFlags.begin();
        }

        const size_t windowsSemaphStart = mGpuSignalSemaphForCurrCmdBuff.size();
        size_t numWindowsPendingSwap = 0u;

        if( submissionType >= SubmissionType::NewFrameIdx )
        {
            if( submissionType >= SubmissionType::EndFrameAndSwap )
            {
                // Get some semaphores so that presentation can wait for this job to finish rendering
                // (one for each window that will be swapped)
                numWindowsPendingSwap = mWindowsPendingSwap.size();
                mVaoManager->getAvailableSemaphores( mGpuSignalSemaphForCurrCmdBuff,
                                                     numWindowsPendingSwap );
            }

            if( !mGpuSignalSemaphForCurrCmdBuff.empty() )
            {
                // We need to signal these semaphores so that presentation
                // can only happen after we're done rendering (presentation may not be the
                // only thing waiting for us though; thus we must set this with NewFrameIdx
                // and not just with EndFrameAndSwap)
                submitInfo.signalSemaphoreCount =
                    static_cast<uint32>( mGpuSignalSemaphForCurrCmdBuff.size() );
                submitInfo.pSignalSemaphores = mGpuSignalSemaphForCurrCmdBuff.begin();
            }
        }

        if( submissionType >= SubmissionType::NewFrameIdx )
        {
            // Ensure mCurrentFence is not nullptr.
            // We *must* have a fence if we're advancing the frameIdx
            getCurrentFence();
        }

        // clang-format off
        submitInfo.commandBufferCount   = static_cast<uint32>( mPendingCmds.size() );
        submitInfo.pCommandBuffers      = &mPendingCmds[0];
        // clang-format on

        const uint8 dynBufferFrame = mVaoManager->waitForTailFrameToFinish();
        VkFence fence = mCurrentFence;  // Note: mCurrentFence may be nullptr

        VkResult result = vkQueueSubmit( mQueue, 1u, &submitInfo, fence );
        // we need some cleanup before checking result

        mGpuWaitSemaphForCurrCmdBuff.clear();

        if( mCurrentFence && mCurrentFenceRefCount > 0 )
        {
            OGRE_ASSERT_MEDIUM( mRefCountedFences.find( mCurrentFence ) == mRefCountedFences.end() );
            mRefCountedFences[mCurrentFence] = RefCountedFence( mCurrentFenceRefCount );
            mCurrentFenceRefCount = 0u;
        }

        mCurrentFence = 0;

        if( fence )
            mPerFrameData[dynBufferFrame].mProtectingFences.push_back( fence );

        mPendingCmds.clear();

        checkVkResult( mOwnerDevice, result, "vkQueueSubmit" );

        if( submissionType >= SubmissionType::EndFrameAndSwap )
        {
            for( size_t windowIdx = 0u; windowIdx < numWindowsPendingSwap; ++windowIdx )
            {
                VkSemaphore semaphore = mGpuSignalSemaphForCurrCmdBuff[windowsSemaphStart + windowIdx];
                const uint32 swapchainIdx = mWindowsPendingSwap[windowIdx]->_swapBuffers( semaphore );
                mVaoManager->notifyPresentationWaitSemaphoreSubmitted( semaphore, swapchainIdx );
            }

            // The VaoManager owns them now: forget them before anything below can throw
            mGpuSignalSemaphForCurrCmdBuff.clear();
        }

        if( submissionType >= SubmissionType::NewFrameIdx )
        {
            mPerFrameData[dynBufferFrame].mCurrentCmdIdx = 0u;
            mVaoManager->_notifyNewCommandBuffer();
        }

        newCommandBuffer();

        if( submissionType >= SubmissionType::EndFrameAndSwap )
        {
            // acquireNextSwapchain must be called after newCommandBuffer()
            for( size_t windowIdx = 0u; windowIdx < numWindowsPendingSwap; ++windowIdx )
                mWindowsPendingSwap[windowIdx]->acquireNextSwapchain();
            mWindowsPendingSwap.clear();
        }
    }
}  // namespace Ogre
