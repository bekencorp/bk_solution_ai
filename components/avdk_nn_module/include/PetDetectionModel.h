// Pet (cat/dog) detection model: 320x320 int8 YOLOv8n vela flatbuffer.
#pragma once

#include "AvdkDetectionModel.h"

typedef void (*petDetectionResultCallbackT)(int class_id, const char *class_name,
                                            float score, int count);

class PetDetectionModel : public AvdkDetectionModel
{
public:
    PetDetectionModel();

    void setModelFilePath(const char *path);
    void setPetDetectionResultCallback(petDetectionResultCallbackT cb);
    void setLetterboxParams(float scale, int pad_top, int pad_left, int orig_w, int orig_h);

    void resolverLoad(void) override;
    void resourceLoad(void) override;
    void resourceUnload(void) override;
    int run(uint8_t *data, uint32_t size, bk_pixel_format_t format) override;

private:
    petDetectionResultCallbackT pet_detection_result_callback_;
    bool checkTensors(void);
};
