void check_archive_verdict(const modules::Archive& archive, const std::string& profiles, const Span& span) {
    try {
        (void)modules::certify(archive, archive.contract, profiles, 100'000'000);
    } catch (const std::exception& failure) {
        throw Diagnostic(span, "cannot independently verify module '" + archive.provider + "': " + failure.what())
            .with_code("E1419").arg("law", archive.provider);
    }
}

// Package one closed provider, its original typed program (including
// certificates), and a session image with the contract's exported operations.
modules::Archive compile_archive(IrProgram program, const Options& options) {
    modules::Archive archive;
    require_valid_lowered_ir(program, "before module packaging");
    if (options.verdict) independent_verdict(program);
    // Record source paths as the image's source map labels them, relative to
    // the sources' common directory, so that the archive names no directory
    // of the machine that built it and the same sources give the same bytes.
    std::map<std::string, std::string> labels;
    archive.evidence = write_nir(program, [&](const std::string& file) -> std::string {
        auto [found, fresh] = labels.emplace(file, std::string{});
        if (fresh) found->second = backend::source_label(program, file);
        return found->second;
    });
    archive.flags = (options.optimize ? 1u : 0u) | (options.elide_nil_checks ? 2u : 0u) |
                    (options.source_map ? 4u : 0u) | (options.lift_hints ? 8u : 0u);
    const auto select = [&] {
        SymbolId provider = no_symbol;
        SymbolId contract = no_symbol;
        for (SymbolId id = 0; id < program.symbols.size(); ++id) {
            const auto& item = program.symbols[id];
            if (item.kind != SymbolKind::Module || !item.constant || !item.generics.empty()) continue;
            for (auto base = item.base; base != no_symbol; base = program.symbols[base].base) {
                if (!has_tag(program.symbols[base], TagId::Injectable)) continue;
                if (provider != no_symbol)
                    throw std::runtime_error("a module archive requires one closed injectable provider");
                provider = id;
                contract = base;
                break;
            }
        }
        if (provider == no_symbol) throw std::runtime_error("no closed provider of an .Injectable module");
        return std::pair{provider, contract};
    };
    const auto [provider, contract] = select();
    const auto& base = program.symbols[contract];
    const auto* digest = find_attribute(base, AttributeId::ContractDigest);
    if (!digest) throw std::runtime_error("missing injectable contract digest");
    archive.contract = digest->value.text;
    archive.id = tag_text(base, TagId::Injectable, "id").value();
    archive.provider = program.symbols[provider].name;
    archive.capabilities = module_capabilities(program, provider, contract);
    std::set<SymbolId> lineage;
    std::set<std::string> operations;
    for (auto scope = contract; scope != no_symbol; scope = program.symbols[scope].base) {
        lineage.insert(scope);
        for (const auto& item : program.symbols) {
            if (item.owner != scope || !item.exported || item.kind != SymbolKind::Function) continue;
            operations.insert(item.name);
        }
    }
    for (auto scope = provider; scope != contract; scope = program.symbols[scope].base)
        lineage.insert(scope);
    std::set<SymbolId> recorded;
    for (const auto& law : program.laws) {
        if (!lineage.contains(law.owner) || law.status == LawStatus::Abstract ||
            !recorded.insert(law.law_symbol).second) continue;
        if (law.status == LawStatus::Tested) ++archive.tested;
        else if (law.certificate) ++archive.certified;
    }
    if (archive.certified && !archive.tested && archive.capabilities.empty())
        archive.certificate = module_certificate(program, contract, provider);
    const auto profiles = options.verdict && !archive.certificate.empty() ? module_profiles(program) : std::string{};
    const auto span = base.span;
    backend::BuildOptions build;
    build.optimize = options.optimize;
    build.elide_nil_checks = options.elide_nil_checks;
    backend::prepare_for_conversion(program, build);
    backend::ConversionOptions conversion;
    conversion.source_map = options.source_map;
    conversion.lift_hints = options.lift_hints;
    conversion.elide_nil_checks = options.optimize && options.elide_nil_checks;
    conversion.reuse_temporary_slots = options.optimize;
    conversion.session_receiver = select().first;
    for (const auto& name : operations) {
        auto id = no_symbol;
        for (auto scope = conversion.session_receiver; scope != no_symbol && id == no_symbol;
             scope = program.symbols[scope].base) {
            for (SymbolId i = 0; i < program.symbols.size(); ++i) {
                const auto& item = program.symbols[i];
                if (item.owner == scope && item.exported && item.kind == SymbolKind::Function && item.name == name) {
                    id = i;
                    break;
                }
            }
        }
        if (id == no_symbol || !program.symbols[id].has_body || !program.symbols[id].generics.empty())
            throw std::runtime_error("no concrete session operation '" + name + "'");
        conversion.session_operations.push_back(id);
    }
    auto result = backend::convert(program, conversion);
    modules::check_image(result.image, archive.capabilities);
    archive.image = nvr::encode(result.image);
    nvr::load(archive.image);
    if (!archive.certificate.empty()) {
        tooling::Json envelope{{"image", modules::artifact_digest(archive.image)},
                      {"evidence", modules::artifact_digest(archive.evidence)},
                      {"operations", tooling::Json::parse(archive.certificate)}};
        archive.certificate = envelope.dump();
        if (archive.certificate.size() > modules::max_certificate_bytes) archive.certificate.clear();
        else if (options.verdict) check_archive_verdict(archive, profiles, span);
    }
    return archive;
}

// In the SDK we can additionally reconstruct the entire archive,
// re-check every proof against the archived bodies and reproduce the image.
// Compare the manifest, evidence and image together, including law counts.
IrProgram proof_input(const Options& options) {
    if (options.files.size() != 1 || options.files.front().extension() != ".nmod") return load_program(options);
    const auto bytes = read_file(options.files.front());
    const auto archive = modules::decode(bytes);
    const auto path = options.files.front().string();
    auto program = options.proof_fuel ? read_nir(archive.evidence, path, nullptr, *options.proof_fuel)
                                      : read_nir(archive.evidence, path);
    auto recorded = options;
    recorded.optimize = archive.flags & 1;
    recorded.elide_nil_checks = archive.flags & 2;
    recorded.source_map = archive.flags & 4;
    recorded.lift_hints = archive.flags & 8;
    recorded.verdict = false;
    auto rebuilt = compile_archive(program, recorded);
    if (archive.certificate.empty()) rebuilt.certificate.clear(); // Original NMOD 1.
    if (modules::encode(rebuilt) != bytes)
        throw std::runtime_error("module manifest or image does not match conversion of its NeuraIR evidence");
    if (options.verdict && !archive.certificate.empty())
        check_archive_verdict(archive, module_profiles(program), program.symbols.at(0).span);
    return program;
}
