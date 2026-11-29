#include <stdio.h>
#include <cuda_runtime.h>

int main(void)
{
    int *device_value = NULL;
    const int repeats = 100;

    if (cudaMalloc((void **)&device_value, sizeof(int)) != cudaSuccess) {
        printf("FAIL: cudaMalloc\n");
        return 1;
    }

    for (int i = 0; i < repeats; i++) {
        int sent = i + 1;
        int received = 0;

        if (cudaMemcpy(device_value, &sent, sizeof(sent),
                       cudaMemcpyHostToDevice) != cudaSuccess ||
            cudaMemcpy(&received, device_value, sizeof(received),
                       cudaMemcpyDeviceToHost) != cudaSuccess ||
            received != sent) {
            printf("FAIL: round %d, sent=%d, received=%d\n",
                   i + 1, sent, received);
            cudaFree(device_value);
            return 1;
        }
    }

    if (cudaFree(device_value) != cudaSuccess) {
        printf("FAIL: cudaFree\n");
        return 1;
    }

    printf("PASS: %d round trips, %d cudaMemcpy calls\n",
           repeats, 2 * repeats);
    return 0;
}