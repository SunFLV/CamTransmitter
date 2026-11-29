package com.camtransmitter.matting;

import android.content.Context;
import android.system.Os;
import android.util.Log;

import com.camtransmitter.settings.MattingBackend;
import com.google.ai.edge.litert.Accelerator;
import com.google.ai.edge.litert.BuiltinNpuAcceleratorProvider;
import com.google.ai.edge.litert.CompiledModel;
import com.google.ai.edge.litert.Environment;
import com.google.ai.edge.litert.LiteRtException;
import com.google.ai.edge.litert.TensorBuffer;

import java.util.List;

/**
 * 手机端人像分割。LiteRT CompiledModel + MediaPipe 的 256×144 自拍分割模型。
 *
 * 故意用 Java 写：LiteRT 2.3 那套 Kotlin API 是用 Kotlin 2.4 编的，而这个工程
 * 用的是 AGP 9 内置的 Kotlin 2.2；Java 编译器不看 Kotlin metadata，于是版本
 * 冲突被关在这个文件里，不用动整个工程的工具链。
 *
 * 按 NPU → GPU → CPU 逐个试配，谁起来了用谁。QNN JIT 首次编译可能要几秒，
 * 发生在打开抠像那一下（重建路径本来就黑屏），之后由 LiteRT 缓存上下文。
 *
 * 所有调用都在 GLES 渲染线程上，类本身不做线程同步。
 */
public final class MattingEngine implements AutoCloseable {
    private static final String TAG = "MattingEngine";
    public static final int MASK_W = 256;
    public static final int MASK_H = 144;
    private static final String MODEL = "models/selfie_segmentation_landscape.tflite";

    public enum AcceleratorKind {
        NPU("NPU (QNN)"), GPU("GPU"), CPU("CPU");

        private final String label;

        AcceleratorKind(String label) {
            this.label = label;
        }

        public String getLabel() {
            return label;
        }
    }

    private static final class Created {
        final CompiledModel model;
        final Environment env;

        Created(CompiledModel model, Environment env) {
            this.model = model;
            this.env = env;
        }
    }

    private final CompiledModel model;
    private final Environment env;
    private final List<TensorBuffer> inputs;
    private final List<TensorBuffer> outputs;

    /** 模型输入 float32 HWC，复用同一个数组避免每帧分配 ~110KB。 */
    private final float[] input = new float[MASK_W * MASK_H * 3];

    /** 平滑后的掩膜，0..1。 */
    private final float[] smoothed = new float[MASK_W * MASK_H];

    /** 交给 GLES 上传的 8-bit 掩膜。 */
    private final byte[] mask = new byte[MASK_W * MASK_H];

    private MattingEngine(Created created, AcceleratorKind backend) throws LiteRtException {
        this.model = created.model;
        this.env = created.env;
        this.inputs = model.createInputBuffers();
        this.outputs = model.createOutputBuffers();
        this.backend = backend;
    }

    private final AcceleratorKind backend;

    public String getBackendLabel() {
        return backend.getLabel();
    }

    public byte[] getMask() {
        return mask;
    }

    /**
     * 喂一帧自上而下的 RGBA（每行 MASK_W*4 字节）并取回平滑后的掩膜。
     *
     * @param smoothing 0..1，越大越粘。0.55 是发丝和跟手性的折中。
     */
    public byte[] infer(byte[] rgba, float smoothing) throws LiteRtException {
        if (rgba.length < MASK_W * MASK_H * 4) {
            throw new IllegalArgumentException("RGBA 帧太短：" + rgba.length);
        }

        int p = 0;
        int o = 0;
        final float inv = 1f / 255f;
        for (int i = 0; i < MASK_W * MASK_H; i++) {
            input[o++] = (rgba[p] & 0xFF) * inv;
            input[o++] = (rgba[p + 1] & 0xFF) * inv;
            input[o++] = (rgba[p + 2] & 0xFF) * inv;
            p += 4;
        }

        inputs.get(0).writeFloat(input);
        model.run(inputs, outputs);
        float[] raw = outputs.get(0).readFloat();

        float a = Math.max(0f, Math.min(0.95f, smoothing));
        float b = 1f - a;
        int n = Math.min(smoothed.length, raw.length);
        for (int i = 0; i < n; i++) {
            float v = Math.max(0f, Math.min(1f, raw[i]));
            float s = smoothed[i] * a + v * b;
            smoothed[i] = s;
            mask[i] = (byte) ((int) (s * 255f));
        }
        return mask;
    }

    @Override
    public void close() {
        try {
            model.close();
        } catch (Throwable e) {
            Log.w(TAG, "关闭 LiteRT 模型异常：" + e.getMessage());
        }
        try {
            if (env instanceof AutoCloseable) ((AutoCloseable) env).close();
        } catch (Throwable e) {
            Log.w(TAG, "关闭 LiteRT Environment 异常：" + e.getMessage());
        }
    }

    /**
     * 按偏好试配，返回 null 表示所有后端都不可用（模型文件缺失也会走到这里）。
     * 不抛异常：NPU delegate 的 JIT 编译在这台设备上真的崩过，那是「功能不可用」，
     * 不是「App 起不来」。
     */
    public static MattingEngine create(Context context, MattingBackend preference) {
        AcceleratorKind[] order;
        switch (preference) {
            case NPU:
            case AUTO:
                order = new AcceleratorKind[]{AcceleratorKind.NPU, AcceleratorKind.GPU, AcceleratorKind.CPU};
                break;
            case GPU:
                order = new AcceleratorKind[]{AcceleratorKind.GPU, AcceleratorKind.CPU};
                break;
            default:
                order = new AcceleratorKind[]{AcceleratorKind.CPU};
                break;
        }

        for (AcceleratorKind kind : order) {
            Created created = tryCreate(context, kind);
            if (created == null) continue;
            try {
                MattingEngine engine = new MattingEngine(created, kind);
                Log.i(TAG, "抠像引擎已启动：" + kind.getLabel() + "（偏好 " + preference.getWire() + "）");
                return engine;
            } catch (LiteRtException e) {
                Log.w(TAG, kind.getLabel() + " 建 buffer 失败，试下一档：" + e.getMessage());
                created.model.close();
            }
        }
        Log.e(TAG, "所有后端都配不起来（偏好 " + preference.getWire() + "），抠像不可用");
        return null;
    }

    private static Created tryCreate(Context context, AcceleratorKind kind) {
        try {
            switch (kind) {
                case NPU: {
                    // QNN 的 HTP skel/stub 在 apk 的 nativeLibraryDir 里，不设这个环境变量
                    // 就会在 JIT 编译阶段报 "No usable Dispatch runtime found"。
                    trySetEnv(context);
                    Environment env = Environment.create(new BuiltinNpuAcceleratorProvider(context));
                    CompiledModel model = CompiledModel.create(
                            context.getAssets(), MODEL,
                            new CompiledModel.Options(Accelerator.NPU), env);
                    return new Created(model, env);
                }
                case GPU:
                    return new Created(CompiledModel.create(
                            context.getAssets(), MODEL,
                            new CompiledModel.Options(Accelerator.GPU)), null);
                default:
                    return new Created(CompiledModel.create(
                            context.getAssets(), MODEL,
                            new CompiledModel.Options(Accelerator.CPU)), null);
            }
        } catch (Throwable e) {
            // 故意连 LinkageError 一起接：NPU delegate 的 .so 在不支持的机型上可能压根不存在。
            Log.w(TAG, kind.getLabel() + " 配不起来，试下一档：" +
                    e.getClass().getSimpleName() + ": " + e.getMessage());
            return null;
        }
    }

    private static void trySetEnv(Context context) {
        try {
            Os.setenv("ADSP_LIBRARY_PATH", context.getApplicationInfo().nativeLibraryDir, true);
        } catch (Throwable e) {
            Log.w(TAG, "设 ADSP_LIBRARY_PATH 失败，NPU 可能不可用：" + e.getMessage());
        }
    }
}
