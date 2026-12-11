/*
 * Copyright (C) 2014-2015 Jolla Ltd.
 * Copyright (C) 2021 Open Mobile Platform LLC.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * Authored by: Mohammed Hassan <mohammed.hassan@jolla.com>
 */

#include "droidmediacamera.h"
#if ANDROID_MAJOR < 8
#include "allocator.h"
#endif
#include <stdio.h>
#include <string>
#include <camera/Camera.h>
#include <camera/CameraParameters.h>
#include <android/log.h>
#if ANDROID_MAJOR > 5 || (ANDROID_MAJOR == 5 && ANDROID_MINOR >= 1)
#include <binder/Binder.h>
#include <binder/IInterface.h>
#include <binder/IServiceManager.h>
#if ANDROID_MAJOR < 7
#include <camera/ICameraService.h>
#else
#include <android/hardware/ICameraService.h>
#endif
#endif
#include <utils/String8.h>
#include <utils/Condition.h>
#if ANDROID_MAJOR >= 8
#include <media/hardware/MetadataBufferType.h>
#endif
#include <media/stagefright/CameraSource.h>
#include <media/openmax/OMX_IVCommon.h>
#include "droidmediabuffer.h"
#include "private.h"

#if ANDROID_MAJOR >= 15
#include <android/content/AttributionSourceState.h>
#endif

#undef LOG_TAG
#define LOG_TAG "DroidMediaCamera"

namespace android {
	int32_t getColorFormat(const char* colorFormat) {
		if (!strcmp(colorFormat, CameraParameters::PIXEL_FORMAT_YUV420P)) {
		   return OMX_COLOR_FormatYUV420Planar;
		}

		if (!strcmp(colorFormat, CameraParameters::PIXEL_FORMAT_YUV422SP)) {
		   return OMX_COLOR_FormatYUV422SemiPlanar;
		}

		if (!strcmp(colorFormat, CameraParameters::PIXEL_FORMAT_YUV420SP)) {
			return OMX_COLOR_FormatYUV420SemiPlanar;
		}

		if (!strcmp(colorFormat, CameraParameters::PIXEL_FORMAT_YUV422I)) {
			return OMX_COLOR_FormatYCbYCr;
		}

		if (!strcmp(colorFormat, CameraParameters::PIXEL_FORMAT_RGB565)) {
		   return OMX_COLOR_Format16bitRGB565;
		}

		if (!strcmp(colorFormat, "OMX_TI_COLOR_FormatYUV420PackedSemiPlanar")) {
		   return OMX_TI_COLOR_FormatYUV420PackedSemiPlanar;
		}
#if (ANDROID_MAJOR == 4 && ANDROID_MINOR >= 2) || ANDROID_MAJOR >= 5
		if (!strcmp(colorFormat, CameraParameters::PIXEL_FORMAT_ANDROID_OPAQUE)) {
			return OMX_COLOR_FormatAndroidOpaque;
		}
#endif
		return -1;
	}
}

extern "C" {

struct _DroidMediaCameraRecordingData
{
    android::sp<android::IMemory> mem;
    nsecs_t ts;
};

struct _DroidMediaCamera
{
    _DroidMediaCamera() :
        m_cb_data(0) {
        memset(&m_cb, 0x0, sizeof(m_cb));
    }

    android::sp<android::Camera> m_camera;
    android::sp<android::CameraListener> m_listener;
    android::sp<DroidMediaBufferQueue> m_queue;
    android::sp<DroidMediaBufferQueue> m_recording_queue;
    DroidMediaCameraCallbacks m_cb;
    void *m_cb_data;
};

class CameraListener;

/* The listener in the callback on this thread, so that a disconnect from
 * inside a callback does not wait for itself. */
static thread_local CameraListener *t_listener_in_callback = NULL;

/* The camera service keeps its listener after disconnect() and calls it from
 * binder threads, also for messages it sent before the disconnect. Each
 * callback runs in a scope that counts it, and detach() waits for the count
 * to drop before droid_media_camera_disconnect() frees the camera; a callback
 * that starts after detach() sees no camera and does nothing. */
class CameraListener : public android::CameraListener {
public:
    CameraListener(DroidMediaCamera *cam) :
        m_cam(cam),
        m_busy(0) {

    }

    void detach()
    {
        android::Mutex::Autolock lock(m_lock);
        int self = t_listener_in_callback == this ? 1 : 0;

        m_cam = NULL;
        if (self) {
            ALOGW("camera disconnected from inside one of its callbacks");
        }
        while (m_busy > self) {
            if (m_idle.waitRelative(m_lock, 5000000000LL) == android::TIMED_OUT) {
                ALOGE("%d camera callback(s) still running after 5 s; disconnecting anyway",
                      m_busy - self);
                break;
            }
        }
    }

private:
    class Scope {
    public:
        explicit Scope(CameraListener *listener) :
            m_listener(listener),
            m_prev(t_listener_in_callback) {
            android::Mutex::Autolock lock(m_listener->m_lock);
            cam = m_listener->m_cam;
            if (cam) {
                ++m_listener->m_busy;
            }
            t_listener_in_callback = m_listener;
        }

        ~Scope() {
            t_listener_in_callback = m_prev;
            if (cam) {
                android::Mutex::Autolock lock(m_listener->m_lock);
                if (--m_listener->m_busy == 0) {
                    m_listener->m_idle.broadcast();
                }
            }
        }

        DroidMediaCamera *cam;

    private:
        CameraListener *m_listener;
        CameraListener *m_prev;
    };

public:

    void notify(int32_t msgType, int32_t ext1, int32_t ext2)
    {
        Scope scope(this);
        DroidMediaCamera *cam = scope.cam;
        if (!cam) {
            return;
        }

        switch (msgType) {
            case CAMERA_MSG_SHUTTER:
                if (cam->m_cb.shutter_cb) {
                    cam->m_cb.shutter_cb(cam->m_cb_data);
                }
                break;

            case CAMERA_MSG_RAW_IMAGE_NOTIFY:
                if (m_cam->m_cb.raw_image_notify_cb) {
                    m_cam->m_cb.raw_image_notify_cb(m_cam->m_cb_data);
                }
                break;

            case CAMERA_MSG_FOCUS:
                if (cam->m_cb.focus_cb) {
                    cam->m_cb.focus_cb(cam->m_cb_data, ext1);
                }
                break;

            case CAMERA_MSG_FOCUS_MOVE:
                if (cam->m_cb.focus_move_cb) {
                    cam->m_cb.focus_move_cb(cam->m_cb_data, ext1);
                }
                break;

            case CAMERA_MSG_ERROR:
                if (cam->m_cb.error_cb) {
                    cam->m_cb.error_cb(cam->m_cb_data, ext1);
                }
                break;

            case CAMERA_MSG_ZOOM:
                if (cam->m_cb.zoom_cb) {
                    cam->m_cb.zoom_cb(cam->m_cb_data, ext1, ext2);
                }
                break;
            default:
                ALOGW("unknown notify message 0x%x", msgType);
                break;
        }
    }

    void postData(int32_t msgType, const android::sp<android::IMemory>& dataPtr,
                  camera_frame_metadata_t *metadata)
    {
        Scope scope(this);
        DroidMediaCamera *cam = scope.cam;
        if (!cam) {
            return;
        }

        int32_t dataMsgType = msgType & ~CAMERA_MSG_PREVIEW_METADATA;
        DroidMediaData mem;

        switch (dataMsgType) {
            case CAMERA_MSG_RAW_IMAGE:
                mem.size = dataPtr->size();
#if ANDROID_MAJOR >= 11
                mem.data = dataPtr->unsecurePointer();
#else
                mem.data = dataPtr->pointer();
#endif

                if (cam->m_cb.raw_image_cb) {
                    cam->m_cb.raw_image_cb(cam->m_cb_data, &mem);
                }
                break;

            case CAMERA_MSG_COMPRESSED_IMAGE:
                mem.size = dataPtr->size();
#if ANDROID_MAJOR >= 11
                mem.data = dataPtr->unsecurePointer();
#else
                mem.data = dataPtr->pointer();
#endif

                if (cam->m_cb.compressed_image_cb) {
                    cam->m_cb.compressed_image_cb(cam->m_cb_data, &mem);
                }
                break;

            case CAMERA_MSG_POSTVIEW_FRAME:
                mem.size = dataPtr->size();
#if ANDROID_MAJOR >= 11
                mem.data = dataPtr->unsecurePointer();
#else
                mem.data = dataPtr->pointer();
#endif
                if (cam->m_cb.postview_frame_cb) {
                    cam->m_cb.postview_frame_cb(cam->m_cb_data, &mem);
                }
                break;

            case CAMERA_MSG_RAW_IMAGE_NOTIFY:
                if (cam->m_cb.raw_image_notify_cb) {
                    cam->m_cb.raw_image_notify_cb(cam->m_cb_data);
                }
                break;

            case CAMERA_MSG_PREVIEW_FRAME:
                mem.size = dataPtr->size();
#if ANDROID_MAJOR >= 11
                mem.data = dataPtr->unsecurePointer();
#else
                mem.data = dataPtr->pointer();
#endif
                if (cam->m_cb.preview_frame_cb) {
                    cam->m_cb.preview_frame_cb(cam->m_cb_data, &mem);
                }
                break;

            case 0:
              // Nothing
              break;

            default:
                ALOGW("unknown postData message 0x%x", dataMsgType);
                break;
        }

        if (metadata && (msgType & CAMERA_MSG_PREVIEW_METADATA)
            && cam->m_cb.preview_metadata_cb) {
            sendPreviewMetadata(cam, metadata);
        }
    }

    void postDataTimestamp(nsecs_t timestamp, int32_t msgType, const android::sp<android::IMemory>& dataPtr)
    {
        Scope scope(this);
        DroidMediaCamera *cam = scope.cam;
        if (!cam) {
            return;
        }

        switch (msgType) {
            case CAMERA_MSG_VIDEO_FRAME:
                if (cam->m_cb.video_frame_cb) {
                    // TODO: revisit this data structure
                    DroidMediaCameraRecordingData *data = new DroidMediaCameraRecordingData;
                    data->mem = dataPtr;
                    data->ts = timestamp;
                    cam->m_cb.video_frame_cb(cam->m_cb_data, data);
                } else {
                    cam->m_camera->releaseRecordingFrame(dataPtr);
                }

                break;

            default:
                ALOGW("unknown postDataTimestamp message 0x%x", msgType);
                break;
        }
    }
#if ANDROID_MAJOR >= 7
    void postRecordingFrameHandleTimestamp(nsecs_t timestamp, native_handle_t* handle) 
    {
    	ALOGW("postRecordingFrameHandleTimestamp - not sure what to do");
    }
#endif

#if ANDROID_MAJOR >= 8
    void postRecordingFrameHandleTimestampBatch(const std::vector<nsecs_t>& timestamps,
                                                const std::vector<native_handle_t*>& handles)
    {
        ALOGW("postRecordingFrameHandleTimestampBatch - not sure what to do");
    }
#endif

    void sendPreviewMetadata(DroidMediaCamera *cam, camera_frame_metadata_t *metadata)
    {
        android::Vector<DroidMediaCameraFace> faces;

        for (int x = 0; x < metadata->number_of_faces; x++) {
            DroidMediaCameraFace face;
            face.left = metadata->faces[x].rect[0];
            face.top = metadata->faces[x].rect[1];
            face.right = metadata->faces[x].rect[2];
            face.bottom = metadata->faces[x].rect[3];
            face.score = metadata->faces[x].score;
            face.id = metadata->faces[x].id;
            face.left_eye[0] = metadata->faces[x].left_eye[0];
            face.left_eye[1] = metadata->faces[x].left_eye[1];
            face.right_eye[0] = metadata->faces[x].right_eye[0];
            face.right_eye[1] = metadata->faces[x].right_eye[1];
            face.mouth[0] = metadata->faces[x].mouth[0];
            face.mouth[1] = metadata->faces[x].mouth[1];

            faces.push_back(face);
        }

        cam->m_cb.preview_metadata_cb(cam->m_cb_data, faces.array(), faces.size());
    }

private:
    android::Mutex m_lock;
    android::Condition m_idle;
    DroidMediaCamera *m_cam;
    int m_busy;
};

DroidMediaBufferQueue *droid_media_camera_get_buffer_queue (DroidMediaCamera *camera)
{
  return camera->m_queue.get();
}

DroidMediaBufferQueue *droid_media_camera_get_recording_buffer_queue (DroidMediaCamera *camera)
{
  return camera->m_recording_queue.get();
}

int droid_media_camera_get_number_of_cameras()
{
#if ANDROID_MAJOR >= 15
    android::content::AttributionSourceState clientAttribution;
    clientAttribution.uid = android::hardware::ICameraService::USE_CALLING_UID;
    clientAttribution.pid = android::hardware::ICameraService::USE_CALLING_PID;
    clientAttribution.deviceId = android::kDefaultDeviceId;
    clientAttribution.packageName = "droidmedia";

    return android::Camera::getNumberOfCameras(clientAttribution, 0);
#else
    return android::Camera::getNumberOfCameras();
#endif
}

bool droid_media_camera_get_info(DroidMediaCameraInfo *info, int camera_number)
{
    android::CameraInfo inf;

#if ANDROID_MAJOR >= 15
    android::content::AttributionSourceState clientAttribution;
    clientAttribution.uid = android::hardware::ICameraService::USE_CALLING_UID;
    clientAttribution.pid = android::hardware::ICameraService::USE_CALLING_PID;
    clientAttribution.deviceId = android::kDefaultDeviceId;
    clientAttribution.packageName = "droidmedia";
#endif

    if (android::Camera::getCameraInfo(camera_number,
#if ANDROID_MAJOR >= 13 && (!defined(LEGACY_ANDROID_13_REVISION) || LEGACY_ANDROID_13_REVISION >= 32)
                                       false/*overrideToPortrait*/,
#endif
#if ANDROID_MAJOR >= 15
                                       clientAttribution,
                                       0,
#endif
                                       &inf) != 0) {
        return false;
    }

    info->orientation = inf.orientation;
    if (inf.facing == CAMERA_FACING_FRONT) {
      info->facing = DROID_MEDIA_CAMERA_FACING_FRONT;
    } else {
      info->facing = DROID_MEDIA_CAMERA_FACING_BACK;
    }

    return true;
}

static bool set_torch_mode_for_camera(const char *camera_id, bool enabled)
{
#if ANDROID_MAJOR > 5 || (ANDROID_MAJOR == 5 && ANDROID_MINOR >= 1)
    if (!camera_id) {
        ALOGE("No camera id specified");
        return false;
    }

    android::sp<android::IServiceManager> service_manager = android::defaultServiceManager();
    android::sp<android::IBinder> binder =
            service_manager->checkService(android::String16("media.camera"));
    if (binder == NULL) {
        ALOGE("Camera service is not available");
        return false;
    }

#if ANDROID_MAJOR < 7
    android::sp<android::ICameraService> camera_service =
            android::interface_cast<android::ICameraService>(binder);
#else
    android::sp<android::hardware::ICameraService> camera_service =
            android::interface_cast<android::hardware::ICameraService>(binder);
#endif
    if (camera_service == NULL) {
        ALOGE("Failed to connect to camera service");
        return false;
    }

    static android::sp<android::IBinder> client_binder = new android::BBinder();
#if ANDROID_MAJOR < 7
    android::status_t status = camera_service->setTorchMode(
            android::String16(camera_id), enabled, client_binder);
    if (status != android::NO_ERROR) {
        ALOGE("Failed to set torch mode for camera %s: %d", camera_id, status);
        return false;
    }
#else
#if ANDROID_MAJOR >= 14
#if ANDROID_MAJOR >= 15
    android::content::AttributionSourceState clientAttribution;
    clientAttribution.uid = android::hardware::ICameraService::USE_CALLING_UID;
    clientAttribution.pid = android::hardware::ICameraService::USE_CALLING_PID;
    clientAttribution.deviceId = android::kDefaultDeviceId;
    clientAttribution.packageName = "droidmedia";
#endif

    android::binder::Status status = camera_service->setTorchMode(
            std::string(camera_id), enabled, client_binder
#if ANDROID_MAJOR >= 15
            , clientAttribution, 0
#endif
            );
#else
    android::binder::Status status = camera_service->setTorchMode(
            android::String16(camera_id), enabled, client_binder);
#endif
    if (!status.isOk()) {
        ALOGE("Failed to set torch mode for camera %s: exception %d",
              camera_id, status.exceptionCode());
        return false;
    }
#endif
    return true;
#else
    (void)camera_id;
    (void)enabled;
    ALOGW("Camera service torch mode is not supported before Android 5.1");
    return false;
#endif
}

static bool set_torch_mode_by_camera_number(int camera_number, bool enabled)
{
    char camera_id[12];
    snprintf(camera_id, sizeof(camera_id), "%d", camera_number);
    return set_torch_mode_for_camera(camera_id, enabled);
}

bool droid_media_camera_set_torch_mode(bool enabled)
{
    static int default_torch_camera = -1;

    if (!enabled) {
        if (default_torch_camera < 0) {
            return false;
        }

        bool success = set_torch_mode_by_camera_number(default_torch_camera, false);
        default_torch_camera = -1;
        return success;
    }

    if (default_torch_camera >= 0) {
        if (set_torch_mode_by_camera_number(default_torch_camera, true)) {
            return true;
        }
        default_torch_camera = -1;
    }

    int camera_count = droid_media_camera_get_number_of_cameras();
    bool found_back_camera = false;

    for (int i = 0; i < camera_count; ++i) {
        DroidMediaCameraInfo info;
        if (!droid_media_camera_get_info(&info, i)
                || info.facing != DROID_MEDIA_CAMERA_FACING_BACK) {
            continue;
        }

        found_back_camera = true;
        if (set_torch_mode_by_camera_number(i, true)) {
            default_torch_camera = i;
            return true;
        }
    }

    if (!found_back_camera && camera_count > 0
            && set_torch_mode_by_camera_number(0, true)) {
        default_torch_camera = 0;
        return true;
    }

    return false;
}

DroidMediaCamera *droid_media_camera_connect(int camera_number)
{
    android::sp<DroidMediaBufferQueue>
      queue(new DroidMediaBufferQueue("DroidMediaCameraBufferQueue"));
    if (!queue->connectListener()) {
        ALOGE("Failed to connect buffer queue listener");
        return NULL;
    }

    DroidMediaCamera *cam = new DroidMediaCamera;
    if (!cam) {
        ALOGE("Failed to allocate DroidMediaCamera");
        return NULL;
    }

#if (ANDROID_MAJOR == 4 && ANDROID_MINOR < 4)
    cam->m_camera = android::Camera::connect(camera_number);
#elif (ANDROID_MAJOR == 4 && ANDROID_MINOR == 4)
    cam->m_camera = android::Camera::connect(camera_number, android::String16("droidmedia"),
					     android::Camera::USE_CALLING_UID);
#else // Force HAL version if defined
#ifdef FORCE_HAL
    ALOGI("Connecting HAL version %d", FORCE_HAL);
    android::OK != android::Camera::connectLegacy(camera_number, FORCE_HAL << 8, android::String16("droidmedia"),
					     android::Camera::USE_CALLING_UID, cam->m_camera);
#else // Default connect
#if (ANDROID_MAJOR >= 15)
    android::content::AttributionSourceState clientAttribution;
    clientAttribution.uid = android::hardware::ICameraService::USE_CALLING_UID;
    clientAttribution.pid = android::hardware::ICameraService::USE_CALLING_PID;
    clientAttribution.deviceId = android::kDefaultDeviceId;
    clientAttribution.packageName = "droidmedia";

    cam->m_camera = android::Camera::connect(camera_number
					     , __ANDROID_API_FUTURE__
					     , false
					     , false
					     , clientAttribution
					     , 0
					     );
#else
#if (ANDROID_MAJOR >= 14)
    cam->m_camera = android::Camera::connect(camera_number, "droidmedia",
#else
    cam->m_camera = android::Camera::connect(camera_number, android::String16("droidmedia"),
#endif
					     android::Camera::USE_CALLING_UID
#if (ANDROID_MAJOR >= 7)
					     , android::Camera::USE_CALLING_PID
#endif
#if (ANDROID_MAJOR >= 12)
					     , __ANDROID_API_FUTURE__
#endif
#if (ANDROID_MAJOR >= 13) && (!defined(LEGACY_ANDROID_13_REVISION) || LEGACY_ANDROID_13_REVISION >= 32)
					     , false
#endif
#if (ANDROID_MAJOR >= 13) && (!defined(LEGACY_ANDROID_13_REVISION) || LEGACY_ANDROID_13_REVISION >= 50)
					     , false
#endif
					      );
#endif
#endif
#endif
    if (cam->m_camera.get() == NULL) {
        delete cam;
        ALOGE("Failed to connect to camera service");
        return NULL;
    }

    cam->m_queue = queue;
    cam->m_queue->attachToCameraPreview(cam->m_camera);

#if ANDROID_MAJOR >= 9
    android::sp<DroidMediaBufferQueue>
      recording_queue(new DroidMediaBufferQueue("DroidMediaCameraBufferRecordingQueue"));
    if (!recording_queue->connectListener()) {
        ALOGE("Failed to connect video buffer queue listener");
    } else {
      cam->m_recording_queue = recording_queue;
      cam->m_recording_queue->attachToCameraVideo(cam->m_camera);
      cam->m_camera->setVideoBufferMode(
                      android::hardware::ICamera::VIDEO_BUFFER_MODE_BUFFER_QUEUE);
    }
#endif

    cam->m_listener = new CameraListener(cam);
    cam->m_camera->setListener(cam->m_listener);

    return cam;
}

bool droid_media_camera_reconnect(DroidMediaCamera *camera) {
    return camera->m_camera->reconnect() == android::NO_ERROR;
}

void droid_media_camera_disconnect(DroidMediaCamera *camera)
{
    camera->m_camera->setListener(NULL);
    camera->m_camera->disconnect();

    /* Callbacks already on their way still hold the listener: wait for them,
     * since the camera and the caller's callback data go away now. The caller
     * must not hold a lock its callbacks take. */
    if (camera->m_listener.get()) {
        static_cast<CameraListener *>(camera->m_listener.get())->detach();
        camera->m_listener.clear();
    }

    camera->m_queue->setCallbacks(0, 0);

#if ANDROID_MAJOR >= 9
    if (camera->m_recording_queue.get()) {
      camera->m_recording_queue->setCallbacks(0, 0);
    }
#endif

    delete camera;
}

bool droid_media_camera_lock(DroidMediaCamera *camera) {
    return camera->m_camera->lock() == android::NO_ERROR;
}

bool droid_media_camera_unlock(DroidMediaCamera *camera) {
    return camera->m_camera->unlock() == android::NO_ERROR;
}

bool droid_media_camera_start_preview(DroidMediaCamera *camera)
{
    return camera->m_camera->startPreview() == android::NO_ERROR;
}

void droid_media_camera_stop_preview(DroidMediaCamera *camera)
{
    camera->m_camera->stopPreview();
}

bool droid_media_camera_is_preview_enabled(DroidMediaCamera *camera)
{
    return camera->m_camera->previewEnabled();
}

bool droid_media_camera_start_recording(DroidMediaCamera *camera)
{
    return camera->m_camera->startRecording() == android::NO_ERROR;
}

void droid_media_camera_stop_recording(DroidMediaCamera *camera)
{
    camera->m_camera->stopRecording();
}

bool droid_media_camera_is_recording_enabled(DroidMediaCamera *camera)
{
    return camera->m_camera->recordingEnabled();
}

bool droid_media_camera_start_auto_focus(DroidMediaCamera *camera)
{
    return camera->m_camera->autoFocus() == android::NO_ERROR;
}

bool droid_media_camera_cancel_auto_focus(DroidMediaCamera *camera)
{
    return camera->m_camera->cancelAutoFocus() == android::NO_ERROR;
}

void droid_media_camera_set_callbacks(DroidMediaCamera *camera, DroidMediaCameraCallbacks *cb, void *data)
{
    memcpy(&camera->m_cb, cb, sizeof(camera->m_cb));
    camera->m_cb_data = data;
}

bool droid_media_camera_send_command(DroidMediaCamera *camera, int32_t cmd, int32_t arg1, int32_t arg2)
{
    return camera->m_camera->sendCommand(cmd, arg1, arg2) == android::NO_ERROR;
}

bool droid_media_camera_store_meta_data_in_buffers(DroidMediaCamera *camera, bool enabled)
{
#if ANDROID_MAJOR < 7
    return camera->m_camera->storeMetaDataInBuffers(enabled) == android::NO_ERROR;
#else
    if (enabled) {
        if (android::OK == camera->m_camera->setVideoBufferMode(
                android::hardware::ICamera::VIDEO_BUFFER_MODE_BUFFER_QUEUE)) {
            ALOGI("Recording in buffer queue mode");
            return true;
        } else if (android::OK == camera->m_camera->setVideoBufferMode(
                android::hardware::ICamera::VIDEO_BUFFER_MODE_DATA_CALLBACK_METADATA)) {
            ALOGI("Recording in callback metadata mode");
            return true;
        }
    }
    camera->m_camera->setVideoBufferMode(
                android::hardware::ICamera::VIDEO_BUFFER_MODE_DATA_CALLBACK_YUV);
    ALOGI("Recording in callback yuv mode");
    return !enabled; // false if metadata mode was requested.
#endif
}

void droid_media_camera_set_preview_callback_flags(DroidMediaCamera *camera, int preview_callback_flag)
{
    camera->m_camera->setPreviewCallbackFlags(preview_callback_flag);
}

bool droid_media_camera_set_parameters(DroidMediaCamera *camera, const char *params)
{
    return camera->m_camera->setParameters(android::String8(params)) == android::NO_ERROR;
}

char *droid_media_camera_get_parameters(DroidMediaCamera *camera)
{
    android::String8 p = camera->m_camera->getParameters();
#if ANDROID_MAJOR >= 14
    if (p.empty()) {
#else
    if (p.isEmpty()) {
#endif
        ALOGE("Failed to get camera parameters");
        return NULL;
    }

    size_t len = p.length();

    char *params = (char *)malloc(len + 1);
    if (!params) {
        ALOGE("Failed to allocate enough memory for camera parameters");
        return NULL;
    }

#if ANDROID_MAJOR >= 14
    memcpy(params, p.c_str(), len);
#else
    memcpy(params, p.string(), len);
#endif
    params[len] = '\0';

    return params;
}

bool droid_media_camera_take_picture(DroidMediaCamera *camera, int msgType)
{
    return camera->m_camera->takePicture(msgType) == android::NO_ERROR;
}

void droid_media_camera_release_recording_frame(DroidMediaCamera *camera, DroidMediaCameraRecordingData *data)
{
    camera->m_camera->releaseRecordingFrame(data->mem);
    delete data;
}

nsecs_t droid_media_camera_recording_frame_get_timestamp(DroidMediaCameraRecordingData *data)
{
    return data->ts;
}

size_t droid_media_camera_recording_frame_get_size(DroidMediaCameraRecordingData *data)
{
    return data->mem->size();
}

void *droid_media_camera_recording_frame_get_data(DroidMediaCameraRecordingData *data)
{
#if ANDROID_MAJOR >= 11
    return data->mem->unsecurePointer();
#else
    return data->mem->pointer();
#endif
}

bool droid_media_camera_enable_face_detection(DroidMediaCamera *camera,
					      DroidMediaCameraFaceDetectionType type, bool enable)
{
  int detection_type = type == DROID_MEDIA_CAMERA_FACE_DETECTION_HW ? CAMERA_FACE_DETECTION_HW :
    CAMERA_FACE_DETECTION_SW;

  int cmd = enable ? CAMERA_CMD_START_FACE_DETECTION : CAMERA_CMD_STOP_FACE_DETECTION;

  return droid_media_camera_send_command (camera, cmd, detection_type, 0);
}

int32_t droid_media_camera_get_video_color_format (DroidMediaCamera *camera)
{

  android::CameraParameters p(camera->m_camera->getParameters());

  return android::getColorFormat(p.get(android::CameraParameters::KEY_VIDEO_FRAME_FORMAT));
}

};

android::sp<android::Camera> droid_media_camera_get_camera (DroidMediaCamera *camera) {
  return camera->m_camera;
}
