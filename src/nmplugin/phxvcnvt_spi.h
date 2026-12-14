//
//  phxvcnvt_spi.h — the private CoreMedia / VideoToolbox decoder-object protocol, declared without
//  Apple's PrivateFramework headers.
//
//  Provenance (both BSD-2-Clause, Copyright (C) 2020 Apple Inc., All rights reserved; redistributed
//  under their licence, see THIRD_PARTY_NOTICES.md):
//    - CMBaseObjectSPI.h and VTVideoDecoderSPI.h from WebKit, pinned at
//      3bfbc200370710495ffa440abdd31b943c83ad7a, under
//      Source/ThirdParty/libwebrtc/Source/webrtc/webkit_sdk/WebKit/.
//    - The vtable-in-an-8-byte-aligned-wrapper trick follows vendor/nvenc/vt/nvencvt_dec.c from
//      nullmoth/nvidia-macos-driver (MIT, Copyright (c) 2026 mickys).
//
//  Only the declarations this plug-in uses are kept. The layouts must not be changed: VideoToolbox
//  reads them positionally.
//
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// CMBaseClassVersion comes from CoreMedia's CMBase.h (uint32_t).

enum { kCMBaseObjectError_ValueNotAvailable = -12783 };

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;
typedef struct OpaqueCMBaseProtocol *CMBaseProtocolID;

typedef OSStatus (*CMBaseObjectCopyPropertyFunction)(CMBaseObjectRef, CFStringRef propertyKey,
                                                     CFAllocatorRef, void *propertyValueOut);
typedef OSStatus (*CMBaseObjectSetPropertyFunction)(CMBaseObjectRef object, CFStringRef propertyKey,
                                                    CFTypeRef propertyValue);

typedef struct {
    CMBaseClassVersion version;
    CFStringRef (*copyProtocolDebugDescription)(CMBaseObjectRef);
} CMBaseProtocol;

typedef struct CMBaseProtocolTableEntry {
    CMBaseProtocolID (*getProtocolID)(void);
    struct CMBaseProtocolVTable *protocolVTable;
} CMBaseProtocolTableEntry;

struct CMBaseProtocolTable {
    uint32_t version;
    uint32_t numSupportedProtocols;
    CMBaseProtocolTableEntry *supportedProtocols;
};

typedef struct CMBaseProtocolVTable {
    const struct OpaqueCMBaseProtocolVTableReserved *reserved;
    const CMBaseProtocol *baseProtocol;
} CMBaseProtocolVTable;

// CoreMedia packs this to 4 bytes: the function pointers sit at offsets 12 + 8n. The class must be
// placed 4 bytes into an 8-byte-aligned wrapper so the linker binds them with chained fixups
// (see phxvcnvt_decoder.mm).
#pragma pack(push, 4)
typedef struct {
    CMBaseClassVersion version;
    size_t derivedStorageSize;

    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (*invalidate)(CMBaseObjectRef);
    void (*finalize)(CMBaseObjectRef);
    CFStringRef (*copyDebugDescription)(CMBaseObjectRef);

    CMBaseObjectCopyPropertyFunction copyProperty;
    CMBaseObjectSetPropertyFunction setProperty;
    OSStatus (*notificationBarrier)(CMBaseObjectRef);
    const struct CMBaseProtocolTable *protocolTable;
} CMBaseClass;
#pragma pack(pop)

typedef struct {
    const struct OpaqueCMBaseVTableReserved *reserved;
    const CMBaseClass *baseClass;
} CMBaseVTable;

CM_EXPORT OSStatus CMDerivedObjectCreate(CFAllocatorRef allocator, const CMBaseVTable *vtable,
                                         CMBaseClassID classId, CMBaseObjectRef *objectOut);
CM_EXPORT void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef object);

// ---- VTVideoDecoder ---------------------------------------------------------------------------

typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;

typedef OSStatus (*VTVideoDecoderFunction_CreateInstance)(FourCharCode codecType,
                                                          CFAllocatorRef allocator,
                                                          VTVideoDecoderRef *instanceOut);
typedef OSStatus (*VTVideoDecoderFunction_StartSession)(VTVideoDecoderRef,
                                                        VTVideoDecoderSession,
                                                        CMVideoFormatDescriptionRef);
typedef OSStatus (*VTVideoDecoderFunction_DecodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame,
                                                       CMSampleBufferRef, VTDecodeFrameFlags,
                                                       VTDecodeInfoFlags *);
typedef OSStatus (*VTVideoDecoderFunction_TBD)();

// WebKit's VTVideoDecoderSPI.h declares these five as TBD (no prototype). The signatures below are
// the ones VideoToolbox calls with; the slots are ordinary function pointers, so the layout is
// unchanged.
typedef OSStatus (*VTVideoDecoderFunction_CopySupportedPropertyDictionary)(
    VTVideoDecoderRef, CFDictionaryRef *);
typedef OSStatus (*VTVideoDecoderFunction_SetProperties)(VTVideoDecoderRef, CFDictionaryRef);
typedef OSStatus (*VTVideoDecoderFunction_CopySerializableProperties)(
    VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
typedef Boolean (*VTVideoDecoderFunction_CanAcceptFormatDescription)(
    VTVideoDecoderRef, CMFormatDescriptionRef);
typedef OSStatus (*VTVideoDecoderFunction_FinishDelayedFrames)(VTVideoDecoderRef);

enum { kVTVideoDecoder_ClassVersion_1 = 1 };

#pragma pack(push, 4)
typedef struct {
    CMBaseClassVersion version;

    VTVideoDecoderFunction_StartSession startSession;
    VTVideoDecoderFunction_DecodeFrame decodeFrame;

    VTVideoDecoderFunction_CopySupportedPropertyDictionary copySupportedPropertyDictionary;
    VTVideoDecoderFunction_SetProperties setProperties;

    VTVideoDecoderFunction_CopySerializableProperties copySerializableProperties;
    VTVideoDecoderFunction_CanAcceptFormatDescription canAcceptFormatDescription;
    VTVideoDecoderFunction_FinishDelayedFrames finishDelayedFrames;
    void *reserved7;
    void *reserved8;
    void *reserved9;
} VTVideoDecoderClass;

typedef struct {
    CMBaseVTable base;
    const VTVideoDecoderClass *videoDecoderClass;
} VTVideoDecoderVTable;
#pragma pack(pop)

VT_EXPORT CMBaseClassID VTVideoDecoderGetClassID(void);
VT_EXPORT CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession session);
VT_EXPORT OSStatus VTDecoderSessionSetPixelBufferAttributes(
    VTVideoDecoderSession session, CFDictionaryRef decompressorPixelBufferAttributes);
VT_EXPORT CFDictionaryRef VTDecoderSessionGetDestinationPixelBufferAttributes(
    VTVideoDecoderSession session);
VT_EXPORT OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession session,
                                                    VTVideoDecoderFrame frame, OSStatus status,
                                                    VTDecodeInfoFlags infoFlags,
                                                    CVImageBufferRef imageBuffer);

// ---- VTVideoEncoder ---------------------------------------------------------------------------
// Layout follows nullmoth/nvidia-macos-driver vendor/nvenc/vt/nvencvt.c (MIT, Copyright (c) 2026
// mickys) and CoreMedia's packed-4 CMBaseClass convention.

typedef CMBaseObjectRef VTVideoEncoderRef;
typedef struct OpaqueVTVideoEncoderSession *VTEncoderSessionRef;
typedef struct OpaqueVTVideoEncoderFrame *VTEncoderFrameRef;

typedef OSStatus (*VTVideoEncoderFunction_StartSession)(VTVideoEncoderRef, VTEncoderSessionRef,
                                                        CMVideoDimensions);
typedef OSStatus (*VTVideoEncoderFunction_EncodeFrame)(VTVideoEncoderRef, VTEncoderFrameRef,
                                                       CVImageBufferRef, CMTime, CMTime,
                                                       CFDictionaryRef, VTEncodeInfoFlags *);
typedef OSStatus (*VTVideoEncoderFunction_CompleteFrames)(VTVideoEncoderRef, CMTime);
typedef OSStatus (*VTVideoEncoderFunction_CopySupportedPropertyDictionary)(VTVideoEncoderRef,
                                                                           CFDictionaryRef *);

enum { kVTVideoEncoder_ClassVersion_1 = 1 };

#pragma pack(push, 4)
typedef struct {
    CMBaseClassVersion version;
    VTVideoEncoderFunction_StartSession startSession;
    VTVideoEncoderFunction_EncodeFrame encodeFrame;
    VTVideoEncoderFunction_CompleteFrames completeFrames;
    VTVideoEncoderFunction_CopySupportedPropertyDictionary copySupportedPropertyDictionary;
    void *reserved[8];
} VTVideoEncoderClass;

typedef struct {
    CMBaseVTable base;
    const VTVideoEncoderClass *encoderClass;
} VTVideoEncoderVTable;
#pragma pack(pop)

VT_EXPORT CMBaseClassID VTVideoEncoderGetClassID(void);
VT_EXPORT OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode codecType, CFDictionaryRef info,
                                                  void *createInstance);
VT_EXPORT OSStatus VTEncoderSessionEmitEncodedFrame(VTEncoderSessionRef session,
                                                    VTEncoderFrameRef frame, OSStatus status,
                                                    VTEncodeInfoFlags infoFlags,
                                                    CMSampleBufferRef sampleBuffer);
VT_EXPORT OSStatus VTEncoderSessionSetPixelBufferAttributes(
    VTEncoderSessionRef session, CFDictionaryRef sourcePixelBufferAttributes);

#ifdef __cplusplus
}
#endif
