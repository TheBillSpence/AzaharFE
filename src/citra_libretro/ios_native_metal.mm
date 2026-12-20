// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "ios_native_metal.h"
#include "ios_composite.inc"

namespace NativeMetal {
namespace {
CAMetalLayer* panel;
id<MTLCommandQueue> commands;
id<MTLRenderPipelineState> copy_pipeline, midpoint_pipeline;

id<MTLRenderPipelineState> MakePipeline(id<MTLLibrary> library, NSString* fragment) {
    MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"az_screen"];
    descriptor.fragmentFunction = [library newFunctionWithName:fragment];
    if (!descriptor.vertexFunction || !descriptor.fragmentFunction) return nil;
    descriptor.colorAttachments[0].pixelFormat = panel.pixelFormat;
    return [panel.device newRenderPipelineStateWithDescriptor:descriptor error:nullptr];
}

Failure Draw(const Frame& frame, const Frame* previous, unsigned& width, unsigned& height) {
    id<MTLTexture> current = (__bridge id<MTLTexture>)frame.texture;
    id<MTLTexture> history = previous ? (__bridge id<MTLTexture>)previous->texture : nil;
    if (!current || current.device != commands.device || current.textureType != MTLTextureType2D ||
        (history && (history.width != current.width || history.height != current.height)))
        return BadDevice;
    id<CAMetalDrawable> drawable = [panel nextDrawable];
    if (!drawable) return Drawable;
    width = static_cast<unsigned>(drawable.texture.width);
    height = static_cast<unsigned>(drawable.texture.height);
    if (drawable.texture.pixelFormat != MTLPixelFormatBGRA8Unorm) return BadDevice;
    id<MTLCommandBuffer> buffer = [commands commandBuffer];
    if (!buffer) return Command;
    buffer.label = history ? @"AzaharFE midpoint" : @"AzaharFE dual screen";
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return Command;
    [encoder setFragmentTexture:current atIndex:0];
    if (history) [encoder setFragmentTexture:history atIndex:1];
    for (unsigned i = 0; i < frame.count; ++i) {
        const auto* rect = frame.rect.data() + 8 * i;
        if (rect[0] >= rect[2] || rect[1] >= rect[3] || rect[4] >= rect[6] || rect[5] >= rect[7])
            continue;
        [encoder setRenderPipelineState:(history && i == 0 ? midpoint_pipeline : copy_pipeline)];
        [encoder setVertexBytes:rect length:8 * sizeof(float) atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [encoder endEncoding];
    [buffer presentDrawable:drawable afterMinimumDuration:1.0 / 60.0];
    [buffer commit];
    // Only the private compositor worker waits. Source slots stay pinned
    // until GPU completion, including when presentation is interrupted.
    [buffer waitUntilCompleted];
    return buffer.status == MTLCommandBufferStatusCompleted ? Ok : Command;
}
} // namespace

void Close() {
    midpoint_pipeline = nil;
    copy_pipeline = nil;
    commands = nil;
    panel = nil;
}
unsigned Open(void* layer) {
    @autoreleasepool {
        panel = (__bridge CAMetalLayer*)layer;
        if (panel.device && panel.pixelFormat == MTLPixelFormatBGRA8Unorm) {
            commands = [panel.device newCommandQueue];
            id<MTLLibrary> library = nil;
#if AZ_HAS_METALLIB
            dispatch_data_t data = dispatch_data_create(az_bytes, sizeof(az_bytes),
                dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            library = [panel.device newLibraryWithData:data error:nullptr];
#endif
            const unsigned kind = library ? 1 : 2;
            if (!library)
                library = [panel.device newLibraryWithSource:[NSString stringWithUTF8String:az_source]
                                                    options:nil error:nullptr];
            if (commands && library) {
                copy_pipeline = MakePipeline(library, @"az_copy");
                midpoint_pipeline = MakePipeline(library, @"az_midpoint");
                if (copy_pipeline && midpoint_pipeline) return kind;
            }
        }
        Close();
        return 0;
    }
}
Failure Render(const Frame& frame, const Frame* previous, bool& extra,
               unsigned& width, unsigned& height) {
    if (previous) {
        @autoreleasepool {
            auto result = Draw(frame, previous, width, height);
            if (result != Ok) return result;
            extra = true;
        }
    }
    @autoreleasepool {
        return Draw(frame, nullptr, width, height);
    }
}
} // namespace NativeMetal
