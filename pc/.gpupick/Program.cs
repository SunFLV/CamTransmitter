using System.Diagnostics;
using Microsoft.ML.OnnxRuntime;
using Microsoft.ML.OnnxRuntime.Tensors;

var model = Path.Combine(AppContext.BaseDirectory, "models", "selfie_segmentation_landscape.onnx");
var input = new float[1 * 3 * 144 * 256];
for (var i = 0; i < input.Length; i++) input[i] = 0.5f;
var tensor = new DenseTensor<float>(input, new[] { 1, 3, 144, 256 });

for (var id = 0; id < 5; id++)
{
    try
    {
        var opts = new SessionOptions { GraphOptimizationLevel = GraphOptimizationLevel.ORT_ENABLE_ALL };
        opts.AppendExecutionProvider_DML(id);
        using var session = new InferenceSession(model, opts);
        var named = NamedOnnxValue.CreateFromTensor("pixel_values", tensor);
        // warmup
        for (var i = 0; i < 2; i++) using (session.Run(new[] { named })) { }
        var sw = Stopwatch.StartNew();
        const int n = 20;
        for (var i = 0; i < n; i++) using (session.Run(new[] { named })) { }
        sw.Stop();
        Console.WriteLine($"device {id}: {sw.Elapsed.TotalMilliseconds / n:0.00} ms/infer");
    }
    catch (Exception e)
    {
        Console.WriteLine($"device {id}: FAIL {e.GetType().Name}: {e.Message.Split('\n')[0]}");
    }
}
