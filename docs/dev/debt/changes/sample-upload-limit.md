# libSceAgcDriver

## change [Sampled and storage views of 1 GiB or more]

- [Sampled and storage views of 1 GiB or more](../../../core/libs/prx/libSceAgcDriver/Graphics/src/ShaderResources.cpp) (libSceAgcDriver) that stay whole log the registered guest range holding their base and how many slices fit. PPSA26344 samples a 1467 MiB cube array window of which only 838 of 2934 slices lie inside its 3380 MiB range. The rest is read from what follows the range; whether those slices are sampled is not measured. A sampled snapshot that needs one upload buffer larger than Vulkan's `maxMemoryAllocationSize` is refused before allocating the snapshot, not shortened to the registered range. A smaller snapshot can still exhaust host memory. Closes when: sampled uploads can stream in bounded pieces without losing layers or overlooking a guest write.
