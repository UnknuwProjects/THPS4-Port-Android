# Custom GPU drivers

The port renders through the phone's system Vulkan driver by default,
and it is written to run on all of them (Adreno, Mali, PowerVR,
Xclipse). If you have a better driver for your GPU - a Turnip build
for Adreno is the usual case - the port can run on that instead.

## How

1. Get the driver as a single Vulkan ICD `.so` file for arm64
   (Turnip releases ship one, often named like
   `libvulkan_freedreno.so` inside their zip - extract it).
2. Put the `.so` in the **Drivers** folder inside the `THPS4` folder
   on the phone's storage:

   ```
   THPS4/
     Drivers/
       libvulkan_freedreno.so
   ```

3. Start the game. If several `.so` files are there, the first by
   name is used. To go back to the system driver, remove the file.

The panel's Graphics page shows which driver is in use, and
`thps4.log` says it too (`GPU driver: ...`).

## Safety

The driver is loaded directly (it must export the standard ICD entry
point, `vk_icdGetInstanceProcAddr`). If it does not load, is not an
ICD, or fails anywhere while the instance, surface or device is being
created, the port tears down what it made and starts again on the
system driver by itself - a bad driver file cannot leave you with a
game that does not start. A driver that loads but renders wrongly is
on you: delete the file and you are back to stock.

Only the `.so` form is supported - AdrenoTools-style zip packages are
not read; extract the `.so` out of them first.
