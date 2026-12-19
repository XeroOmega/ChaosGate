// Compiles one entry point of a WGSL file to SPIR-V the way wgpu-hal 30.0.1 does on Vulkan 1.3+ devices
// (SPIR-V 1.6, LABEL_VARYINGS | FORCE_POINT_SIZE, index bounds checks restricted, buffer and binding array unchecked).
// usage: naga-spv <file.wgsl> <entry point> <unchecked|restrict: image load policy> <out.spv>
// Prints the word count and the FNV-1a 64 hash shaderpatch matches on.
use naga::back::spv;
use naga::proc::{BoundsCheckPolicies, BoundsCheckPolicy};

fn fnv1a(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf29ce484222325, |h, &b| (h ^ b as u64).wrapping_mul(0x100000001b3))
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() != 5 {
        eprintln!("usage: naga-spv <file.wgsl> <entry point> <unchecked|restrict> <out.spv>");
        std::process::exit(2);
    }
    let src = std::fs::read_to_string(&args[1]).expect("read WGSL");
    let module = naga::front::wgsl::parse_str(&src).unwrap_or_else(|e| {
        eprintln!("{}", e.emit_to_string(&src));
        std::process::exit(1)
    });
    let info = naga::valid::Validator::new(naga::valid::ValidationFlags::all(), naga::valid::Capabilities::all())
        .validate(&module)
        .unwrap_or_else(|e| {
            eprintln!("{}", e.emit_to_string(&src));
            std::process::exit(1)
        });
    let image_load = match args[3].as_str() {
        "unchecked" => BoundsCheckPolicy::Unchecked,
        "restrict" => BoundsCheckPolicy::Restrict,
        other => panic!("image load policy {other}"),
    };
    let ep = module.entry_points.iter().find(|e| e.name == args[2]).expect("entry point");
    let mut options = spv::Options::default();
    options.lang_version = (1, 6);
    options.flags = spv::WriterFlags::LABEL_VARYINGS | spv::WriterFlags::FORCE_POINT_SIZE;
    options.capabilities = None;
    options.bounds_check_policies = BoundsCheckPolicies {
        index: BoundsCheckPolicy::Restrict,
        buffer: BoundsCheckPolicy::Unchecked,
        image_load,
        binding_array: BoundsCheckPolicy::Unchecked,
    };
    options.zero_initialize_workgroup_memory = spv::ZeroInitializeWorkgroupMemoryMode::Native;
    options.force_loop_bounding = true;
    options.ray_query_initialization_tracking = true;
    let pipeline = spv::PipelineOptions { entry_point: ep.name.clone(), shader_stage: ep.stage };
    let (module, info) = naga::back::pipeline_constants::process_overrides(
        &module, &info, Some((ep.stage, &ep.name)), &Default::default()).expect("overrides");
    let words = spv::write_vec(&module, &info, &options, Some(&pipeline)).expect("SPIR-V");
    let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    std::fs::write(&args[4], &bytes).expect("write");
    println!("{} words, hash {:016x}", words.len(), fnv1a(&bytes));
}
