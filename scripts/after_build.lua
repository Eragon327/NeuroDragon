-- Package layout for bin/<modName>/.
--
-- Replaces @levibuildscript/modpacker, which only copies the DLL, its PDB and
-- manifest.json. This mod also ships lang/*.json - the catalogue ll::i18n loads
-- from <mod>/lang.
--
-- The 266 MB NR model (nvngx_dlssnr.dll) is deliberately NOT packaged: it is
-- dropped into mods/NeuroDragon/nr-runtime/ by hand (any file name; start-up
-- archives loose copies and renames them by content). utils::ensureApplicationModel
-- links the chosen build next to the executable at load time, which is where the
-- NGX core looks.
--
-- The Streamline runtime IS packaged: those five sl.*.dll files are MIT and live
-- in vendor/streamline/ (provenance there), so fg-runtime/ is copied into the
-- build. `scripts/release.py` re-hashes every one of them against its pin, so a
-- stale or edited vendor directory fails the release instead of shipping.

function string_formatter(str, variables)
    return str:gsub("%${(.-)}", function(var)
        return variables[var] or "${" .. var .. "}"
    end)
end

function pack_mod(target, mod_define)
    import("lib.detect.find_file")

    local manifest_path = find_file("manifest.json", os.projectdir())
    if not manifest_path then
        cprint("${bright yellow}warn: ${reset}not found manifest.json in root dir!")
        return
    end

    local outdir = path.join(os.projectdir(), "bin", mod_define.modName)
    os.mkdir(outdir)

    -- engine output
    local targetfile = target:targetfile()
    os.cp(targetfile, path.join(outdir, mod_define.modFile))
    local pdbfile = path.join(path.directory(targetfile), path.basename(targetfile) .. ".pdb")
    if os.isfile(pdbfile) then
        os.cp(pdbfile, path.join(outdir, path.basename(mod_define.modFile) .. ".pdb"))
    end

    -- manifest.json (${modName} / ${modFile} / ${modVersion} / ${modPlatform})
    -- NB: string_formatter returns (text, replacedCount); assigning first keeps
    -- the count from being passed to io.writefile as its third argument.
    local manifest  = io.readfile(manifest_path)
    local formatted = string_formatter(manifest, mod_define)
    io.writefile(path.join(outdir, "manifest.json"), formatted)

    -- i18n catalogue; <mod>/lang is where ll::i18n looks
    local langsrc = path.join(os.projectdir(), "src", "lang")
    local langdst = path.join(outdir, "lang")
    os.rm(langdst)
    if os.isdir(langsrc) then
        os.cp(langsrc, langdst)
        local count = #os.files(path.join(langdst, "*.json"))
        cprint("${bright green}[mod Packer]: ${reset}lang/ (%d files)", count)
    else
        cprint("${bright yellow}warn: ${reset}src/lang is missing, the mod will log i18n keys")
    end

    -- Streamline runtime for frame generation. Kept in vendor/ (git) and copied
    -- into the build so `flow.py deploy` and the release zip share one layout.
    local fgsrc = path.join(os.projectdir(), "vendor", "streamline")
    local fgdst = path.join(outdir, "fg-runtime")
    os.rm(fgdst)
    if os.isdir(fgsrc) then
        os.mkdir(fgdst)
        local packed = 0
        for _, name in ipairs({ "sl.interposer.dll", "sl.common.dll", "sl.dlss_g.dll",
                                "sl.reflex.dll", "sl.pcl.dll",
                                "LICENSE-Streamline.txt", "THIRD_PARTY_NOTICES.md" }) do
            local src = path.join(fgsrc, name)
            if os.isfile(src) then
                os.cp(src, path.join(fgdst, name))
                packed = packed + 1
            else
                cprint("${bright yellow}warn: ${reset}vendor/streamline/%s is missing", name)
            end
        end
        cprint("${bright green}[mod Packer]: ${reset}fg-runtime/ (%d files, Streamline 2.14.16)", packed)
    else
        cprint("${bright yellow}warn: ${reset}vendor/streamline is missing - "
               .. "the package would have no frame generation runtime")
    end

    -- NGX feature runtimes (NVIDIA RTX SDKs License, not CC0 - vendor/ngx/README.md).
    -- They ride inside the package and utils::ensureApplicationRuntime links them next
    -- to the exe at load time, because NGX only looks there.
    local ngxsrc = path.join(os.projectdir(), "vendor", "ngx")
    local ngxdst = path.join(outdir, "ngx")
    os.rm(ngxdst)
    if os.isdir(ngxsrc) then
        os.mkdir(ngxdst)
        local packed = 0
        for _, name in ipairs({ "nvngx_dlss.dll", "nvngx_dlssg.dll", "nvngx_dlss.license.txt" }) do
            local src = path.join(ngxsrc, name)
            if os.isfile(src) then
                os.cp(src, path.join(ngxdst, name))
                packed = packed + 1
            else
                cprint("${bright yellow}warn: ${reset}vendor/ngx/%s is missing", name)
            end
        end
        cprint("${bright green}[mod Packer]: ${reset}ngx/ (%d files, NVIDIA RTX SDKs)", packed)
    else
        cprint("${bright yellow}warn: ${reset}vendor/ngx is missing - "
               .. "the package would carry no nvngx_dlss/dlssg runtime")
    end

    cprint("${bright green}[mod Packer]: ${reset}mod already generated to " .. outdir)
end

return {
    pack_mod = pack_mod,
    string_formatter = string_formatter,
}
