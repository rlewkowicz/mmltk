# Multi Model Loader Toolkit

MMLTK lets you train computer vision models, run them on live video and turn
the results into labeled training images. Try it first on a photo on your
screen. You can see what the model picks out without preparing a dataset.

[![Live draws masks over people and bags in a group photo open in Firefox](../docs/screenshots/live.webp)](../docs/screenshots/live.webp)

*The browser in front shows the original photo. The Live preview behind it
shows RF-DETR Seg Nano’s masks. Open the image for a closer look.*

## Build and launch

You’ll need Linux on an x86-64-v3 CPU, Docker with Buildx, an NVIDIA GPU
available inside containers and a Wayland desktop. On a new machine,
[set up the host](../docs/build.md#fresh-ubuntu-host) first. Then run these
commands from the root of the [MMLTK checkout](https://github.com/rlewkowicz/mmltk).

```bash
./tools/bootstrap/bootstrap_mmltk.sh --launch "$PWD" --build-tools
./mmltk --build
./mmltk --gui
```

The first command builds the wrapper. The second packages the application.
Next time, use just the last line to open the desktop.

## Segment a photo

1. Open a group photo on the monitor you want to capture. If you have
   two monitors, put MMLTK on the other one to avoid capturing its preview.
2. In **Live**, select **Screen** and choose a GPU. Turn on **Enable model**.
   For the example above, use **RF-DETR Seg Nano** with **TensorRT**.
3. Click **Start Live** and choose the monitor in the desktop prompt.
   Live opens the [crop editor](../docs/gui-interaction.md#models-and-crops).
4. Use **Full source** if the monitor fits. Otherwise, choose **Add crop**
   below the preview and drag the rectangle and its edges to fit the photo.
   Choose **Apply and save** to start processing.
5. When the model is ready, look for masks over the people it detects.
   Move the photo within the capture area to see the masks follow them.
6. Click **Stop Live** to end capture. Choose **Show last frame** to
   [review the last result](../docs/gui-interaction.md#review-the-last-frame).

If you see the photo without any masks, check the model’s status in
[Live](../docs/gui-interaction.md#models-and-crops). Open
[Status](../docs/gui-interaction.md#session-status) for errors and warnings.

## Build a training set

1. Choose **Start Live** again, select the monitor and check the crop.
   Choose **Apply and save** to resume processing.
2. In [Samples](../docs/live-samples.md#choose-what-to-save), choose a
   destination. Set **Training sample** to **Full image** and choose
   **Capture size** so you can save without a compiled dataset.
3. Choose **Hold frame** and wait for the held image. Choose **Keep** to
   save it, or **Refine** to correct its labels in Annotate and then
   **Save reviewed training sample**.
4. After **Keep**, find the **Compilable segment** path in **Samples**.
   For a reviewed sample, use the path in the save receipt in Annotate.
   [Compile that directory](../docs/datasets.md#compile-and-inspect) and open
   **Explore** to check the images and masks together.

[![Explore gallery with labels, boxes and masks over COCO validation images](../docs/screenshots/explore.webp)](../docs/screenshots/explore.webp)

Check the [gallery](../docs/gui-interaction.md#explore-gallery-and-displayed-geometry)
for missing labels. Open an image and zoom in to inspect individual masks.

[![Explore viewer showing where masks meet in a crowd](../docs/screenshots/explore-viewer.webp)](../docs/screenshots/explore-viewer.webp)

## Train a model

Choose [training inputs and a destination](../docs/rfdetr-workflows.md#training-inputs-and-output-destination)
in **Train**. Follow the [RF-DETR workflow](../docs/rfdetr-workflows.md)
to select an initialization method, start training and evaluate the result.

[![Train dashboard showing loss and learning rates for RF-DETR Nano on COCO](../docs/screenshots/train.webp)](../docs/screenshots/train.webp)

The [training dashboard](../docs/gui-interaction.md#training-dashboard) tracks
the active pass and lets you compare saved runs. To use trained weights outside
the training session, [prepare a deployment artifact](../docs/rfdetr-workflows.md#deployment-precision).
