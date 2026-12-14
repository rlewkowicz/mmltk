"""Exercise both cards using the selected prebuilt PyTorch/CUDA payload."""
import os
import torch

print(f"torch={torch.__version__} cuda={torch.version.cuda} driver order={os.getenv('CUDA_DEVICE_ORDER')}", flush=True)
assert torch.cuda.device_count() >= 2, "both workstation GPUs must be visible"
for device in range(torch.cuda.device_count()):
    print(f"GPU {device}: {torch.cuda.get_device_name(device)}", flush=True)
    for dtype in (torch.float16, torch.bfloat16):
        # Nonuniform small integer products have an independently computed exact reference.
        a = (torch.arange(256 * 256).reshape(256, 256) % 5 - 2).float()
        b = (torch.arange(256 * 256).reshape(256, 256) % 7 - 3).float()
        reference = (a @ b).to(dtype)
        got = a.to(device=f"cuda:{device}", dtype=dtype) @ b.to(device=f"cuda:{device}", dtype=dtype)
        torch.cuda.synchronize(device)
        torch.testing.assert_close(got.cpu(), reference, rtol=0, atol=0)
        print(f"  {dtype}: 256x256 full-output GEMM PASS", flush=True)
print("PASS: both cards, FP16/BF16, complete outputs verified", flush=True)
