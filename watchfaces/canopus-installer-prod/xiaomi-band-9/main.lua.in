-- Production Canopus installer for Xiaomi Band 9 (192x490, LuaLVGL v8).
--
-- Run performs, in order:
--   NSH mw/exec stage-1 -> stage-2 -> Supervisor constructor
--   -> apply restored boot intents -> INSTALL 0 -> 1 -> 2.
-- Loading happens only after the explicit Run click. After the Supervisor is
-- available, the fixed registration sequence is issued directly from that click;
-- this page has no external scheduling dependency.

local lvgl = require("lvgl")

local TARGET_ID = "xiaomi-band-9-3.1.35"
-- Runtime token this build binds to (3.1.35 OTA still reports 3.1.32).
local EXPECTED_VERSION = "3.1.35"
local VERSION_LABEL = "v0.3.35-1"
-- Diagnostic only: set true in a test package to run without touch input.
local AUTORUN = false
local MANAGER_ICON_RESOURCE = SCRIPT_PATH .. "manager_icon.bin"
local MANAGER_ICON_PATH = "/data/canopus/manager_icon.bin"
local STAGE2_PATH = "/data/canopus/stage2.bin"
local SUPERVISOR_PATH = "/data/canopus/supervisor.elf"
local DEVICE_PATH = "/dev/canopus"
local MODULE_MIN_SIZE = 512
local MODULE_MAX_SIZE = 262144
local STATUS_SIZE = 384
local CPC2_MAGIC = 0x43504332
local CPC2_HEADER = 36
local CPC2_ABI_MAJOR = 2
local CMD_QUERY_DEVICE = 9
local CMD_INSTALL = 13
local CMD_RESTORE_AFTER_BOOT = 14
local CMD_OPEN_MANAGER = 29
local RESULT_COMPLETED = 5
local request_id = 0
local STAGE0_ENTRY_MARKER = 0xA5A5A5A5
local STAGE0_ENTRY_PROBE_MARKER = 0x5A5A5A5A
local STAGE1_RESULT_SENTINEL = 0x7FFFFFFE
local STAGE1_ENTRY_MARKER = 0xA1A1A1A1
local STAGE0_DIAGNOSTIC = "stage-fixed-continuation-v1"

local target_id
local profile
local stage1_resource
local stage2_resource
local supervisor_resource
-- The shared UI object; set_status below runs before it exists.
local ui
local run_phase = 1
local run_active = false
local primary_mode = "install"   -- install | open | disabled
local operation = nil            -- "run" | "clear" while busy
local module_warning = nil
local run_attempted = false
local clear_armed = false

local function run(command)
    print("[canopus-installer-prod:band9] exec: " .. command)
    local ok = os.execute(command)
    return ok == true or ok == 0
end

local function read_all(path, mode)
    if type(io) ~= "table" or type(io.open) ~= "function" then return nil end
    local file = io.open(path, mode or "rb")
    if not file then return nil end
    local content = file:read("*a")
    file:close()
    return content
end

local function build_prop_value(key)
    local content = read_all("/etc/build.prop", "r")
    if type(content) ~= "string" then return nil end
    for line in (content .. "\n"):gmatch("([^\n]*)\n") do
        local k, v = line:gsub("\r$", ""):match("^([^=]+)=(.*)$")
        if k == key then return v end
    end
    return nil
end

local function write_all(path, content)
    local file = io.open(path, "wb")
    if not file then return false end
    local write_ok, write_result = pcall(file.write, file, content)
    local close_ok, close_result = pcall(file.close, file)
    return write_ok and write_result ~= nil and close_ok and close_result ~= nil
end

local function mpu_rbar_attr(access_attr)
    if access_attr == 0 then return 0x02 end
    if access_attr == 1 or access_attr == 2 then return 0x06 end
    if access_attr == 3 then return 0x03 end
    if access_attr == 4 then return 0x07 end
    return nil
end

local function load_profile(selected_target)
    local path = SCRIPT_PATH .. "canopus_loader_profile-" .. selected_target .. ".bin"
    local source = read_all(path, "r")
    if type(source) ~= "string" then return nil end
    local compiler = loadstring or load
    if type(compiler) ~= "function" then return nil end
    local compiled, chunk = pcall(compiler, source)
    if not compiled or type(chunk) ~= "function" then return nil end
    local loaded, value = pcall(chunk)
    if not loaded or type(value) ~= "table"
        or value.target_id ~= selected_target
        or value.status ~= "STATIC_RECOVERED"
        or type(value.device_status) ~= "string"
        or (value.cave_original_known ~= nil
            and type(value.cave_original_known) ~= "boolean")
        or (value.loader_family ~= "nsh-mw-stage1-stage2" and value.loader_family ~= "staged-kmem-mpu") then
        return nil
    end
    for _, key in ipairs({
        "memalign", "free", "kmem_malloc", "kmem_free", "mpu_alloc", "mpu_configure", "mpu_release",
        "mpu_sync", "mpu_rnr", "mpu_rbar", "mpu_rlar", "mpu_region_count",
        "exec_access_attr", "exec_mem_attr", "rw_access_attr", "cave",
        "cave_result", "stage0_size", "stage0_region", "stage0_exec_size",
    }) do
        if type(value[key]) ~= "number" then return nil end
    end
    if (value.exec_access_attr ~= 1 and value.exec_access_attr ~= 2)
        or value.rw_access_attr ~= 0
        or value.exec_mem_attr < 0 or value.exec_mem_attr > 7
        or value.exec_mem_attr ~= math.floor(value.exec_mem_attr)
        or type(value.cave_original) ~= "table"
        or #value.cave_original ~= 8 then
        return nil
    end
    return value
end

local function select_target()
    local loaded_profile = load_profile(TARGET_ID)
    if not loaded_profile then return false end
    target_id = TARGET_ID
    profile = loaded_profile
    stage1_resource = SCRIPT_PATH .. "canopus_stage1-" .. target_id .. ".bin"
    stage2_resource = SCRIPT_PATH .. "canopus_stage2-" .. target_id .. ".bin"
    supervisor_resource = SCRIPT_PATH .. "canopus_supervisor-" .. target_id .. ".bin"
    return true
end

local function verify_module_file(path)
    if type(io) ~= "table" or type(io.open) ~= "function" then
        return false, "io.open unavailable"
    end
    local file = io.open(path, "rb")
    if not file then return false, "missing exact Band 9 Supervisor" end
    local header = file:read(20)
    local size = file:seek("end")
    file:close()
    if type(header) ~= "string" or #header ~= 20
        or header:sub(1, 4) ~= "\127ELF"
        or header:byte(5) ~= 1 or header:byte(6) ~= 1
        or header:byte(7) ~= 1 then
        return false, "resource is not ELF32 little-endian"
    end
    local elf_type = header:byte(17) + header:byte(18) * 0x100
    local machine = header:byte(19) + header:byte(20) * 0x100
    if elf_type ~= 1 or machine ~= 40 then
        return false, "resource is not relocatable ARM ELF"
    end
    if type(size) ~= "number" or size < MODULE_MIN_SIZE
        or size > MODULE_MAX_SIZE then
        return false, "unexpected supervisor size"
    end
    return true
end

local function resources_ready()
    if type(profile) ~= "table" then return false end
    for _, item in ipairs({
        { stage1_resource, "r" },
        { stage2_resource, "rb" },
        { supervisor_resource, "rb" },
    }) do
        local file = io.open(item[1], item[2])
        if not file then return false end
        file:close()
    end
    return verify_module_file(supervisor_resource)
end

local function supervisor_present()
    local file = io.open(DEVICE_PATH, "rb")
    if not file then return false end
    file:close()
    return true
end

local function shell_word(address)
    local output = "/data/canopus/bootstrap-word.txt"
    if not run(string.format("mw %08x 4 > %s", address, output)) then return nil end
    local text = read_all(output, "r")
    if type(text) ~= "string" then return nil end
    local value = text:match("=%s*0[xX]([0-9a-fA-F]+)")
        or text:match("%-%>%s*0[xX]([0-9a-fA-F]+)")
    return value and tonumber(value, 16) or nil
end

local function run_sequence(commands, separator)
    return run(table.concat(commands, separator or "; "))
end

local function check_cave()
    if profile.cave_original_known == false then return true end
    for index, expected in ipairs(profile.cave_original) do
        if shell_word(profile.cave + (index - 1) * 4) ~= expected then
            return false
        end
    end
    return true
end

local function write_words(address, words)
    for index, value in ipairs(words) do
        if not run(string.format("mw %08x=%08x",
            address + (index - 1) * 4, value)) then
            return false
        end
    end
    return true
end

local function restore_cave()
    if profile.cave_original_known == false then return true end
    return write_words(profile.cave, profile.cave_original)
end

local function mpu_rlar_attr(mem_attr)
    return (mem_attr * 2) % 16 + 1
end

local function stage0_mpu_values()
    local limit = profile.cave + profile.stage0_exec_size - 32
    -- Publish writable while the old RLAR can still cover a live task stack, then
    -- narrow to RX only after the new limit confines the region to the mailbox.
    return profile.cave + mpu_rbar_attr(profile.rw_access_attr),
        profile.cave + mpu_rbar_attr(profile.exec_access_attr),
        limit + mpu_rlar_attr(profile.exec_mem_attr)
end

local function mpu_sync_command()
    return string.format("exec 0x%08x", profile.mpu_sync)
end

-- A cave exec that never returns skips the release queued behind it, leaving
-- stage-0's region armed read-only for the rest of the boot (this firmware does
-- not reprogram the MPU per task); the next cave write then faults at the cave
-- base with MemManage on 3.1.32/3.1.190.
local function stage0_mpu_release()
    return run_sequence({
        string.format("mw %08x=%08x", profile.mpu_rnr,
            profile.stage0_region),
        string.format("mw %08x=00000000", profile.mpu_rlar),
        mpu_sync_command(),
    })
end

local function stage0_exec_with_mpu(address, prefix, keep_region, postfix)
    local writable_rbar, executable_rbar, rlar = stage0_mpu_values()
    local commands = {}
    if prefix then
        for _, command in ipairs(prefix) do
            commands[#commands + 1] = command
        end
    end
    commands[#commands + 1] = string.format("mw %08x=%08x", profile.mpu_rnr,
        profile.stage0_region)
    commands[#commands + 1] = string.format("mw %08x=%08x",
        profile.mpu_rbar, writable_rbar)
    commands[#commands + 1] = string.format("mw %08x=%08x", profile.mpu_rlar, rlar)
    commands[#commands + 1] = string.format("mw %08x=%08x",
        profile.mpu_rbar, executable_rbar)
    commands[#commands + 1] = mpu_sync_command()
    commands[#commands + 1] = string.format("exec 0x%08x", profile.cave + 1)
    if address then
        commands[#commands + 1] = string.format("mw %08x=%08x", profile.mpu_rnr,
            profile.stage0_region)
        commands[#commands + 1] = string.format("mw %08x=00000000", profile.mpu_rlar)
        commands[#commands + 1] = mpu_sync_command()
        commands[#commands + 1] = string.format("exec 0x%08x", address)
        if postfix then
            for _, command in ipairs(postfix) do
                commands[#commands + 1] = command
            end
        end
    elseif not keep_region then
        commands[#commands + 1] = string.format("mw %08x=%08x", profile.mpu_rnr,
            profile.stage0_region)
        commands[#commands + 1] = string.format("mw %08x=00000000", profile.mpu_rlar)
        commands[#commands + 1] = mpu_sync_command()
    end
    return run(table.concat(commands, "; ")), nil
end

local function execute_stage0_trampoline()
    local exec_ok, mpu_error = stage0_exec_with_mpu(nil, nil, false)
    if mpu_error then return nil, mpu_error end
    local result = shell_word(profile.cave_result)
    if result == nil then return nil, "stage-0 result read failed" end
    if result == profile.cave_result and not exec_ok then
        return nil, "stage-0 exec parser rejected target ["
            .. STAGE0_DIAGNOSTIC .. "]"
    end
    return result
end

local function call_mailbox(callable, r0, r1)
    local probe = {
        -- bx lr: the probe only has to prove the cave executes. Branching
        -- into exec_handler+0x45 lands mid-function and the epilogue pops a
        -- synthetic frame (UsageFault on 3.1.32/3.1.190).
        0x49034802, 0x4A036008, 0xBF004770,
        STAGE0_ENTRY_PROBE_MARKER, profile.cave_result, profile.exec_handler + 0x45,
    }
    local trampoline = {
        0x8F4FF3BF, 0x8F6FF3BF,
        0x49064805, 0x4B074A06, 0x4B076013, 0x4A044798,
        0x4B066010, 0xBF004718,
        r0, r1, profile.cave_result, STAGE0_ENTRY_MARKER, callable,
        profile.exec_handler + 0x45,
    }
    if not check_cave() then return nil, "stage-0 preflight mismatch" end
    if not run(string.format("mw %08x=%08x", profile.cave_result,
        profile.cave_result)) then
        return nil, "stage-0 result sentinel write failed"
    end
    stage0_mpu_release()
    if not write_words(profile.cave, probe) then
        restore_cave()
        return nil, "stage-0 entry probe write failed"
    end
    local probe_result, probe_error = execute_stage0_trampoline()
    if probe_error then
        restore_cave()
        return nil, probe_error
    end
    if probe_result == profile.cave_result then
        restore_cave()
        return nil, "stage-0 entry probe returned sentinel ["
            .. STAGE0_DIAGNOSTIC .. "]"
    end
    if probe_result ~= STAGE0_ENTRY_PROBE_MARKER then
        restore_cave()
        return nil, string.format("stage-0 entry probe result=0x%08x ["
            .. STAGE0_DIAGNOSTIC .. "]", probe_result)
    end
    if not run(string.format("mw %08x=%08x", profile.cave_result,
        profile.cave_result)) then
        restore_cave()
        return nil, "stage-0 result sentinel write failed"
    end
    stage0_mpu_release()
    if not write_words(profile.cave, trampoline) then
        restore_cave()
        return nil, "stage-0 mailbox write failed"
    end
    local result, callback_error = execute_stage0_trampoline()
    if callback_error then
        restore_cave()
        return nil, callback_error
    end
    if not restore_cave() or not check_cave() then
        return nil, "stage-0 mailbox restore failed"
    end
    if result == nil then return nil, "stage-0 result read failed" end
    if result == profile.cave_result then
        return nil, "stage-0 callback returned result sentinel ["
            .. STAGE0_DIAGNOSTIC .. "]"
    end
    if result == STAGE0_ENTRY_MARKER then
        return nil, "stage-0 callback did not return ["
            .. STAGE0_DIAGNOSTIC .. "]"
    end
    return result
end

local function barrier_and_exec(address, region, rbar, rlar)
    local trampoline = {
        0x8F4FF3BF, 0x8F6FF3BF, 0x47702001, 0, 0, 0, 0, 0,
    }
    if not check_cave() then return false end
    if not run(string.format("mw %08x=%08x", profile.cave_result,
        STAGE1_RESULT_SENTINEL)) then
        return false
    end
    stage0_mpu_release()
    if not write_words(profile.cave, trampoline) then
        restore_cave()
        return false
    end
    local commands = {
        string.format("mw %08x=%08x", profile.mpu_rnr, region),
        string.format("mw %08x=%08x", profile.mpu_rbar,
            address + mpu_rbar_attr(profile.rw_access_attr)),
        string.format("mw %08x=%08x", profile.mpu_rlar, rlar),
        string.format("mw %08x=%08x", profile.mpu_rbar, rbar),
    }
    local release_stage1 = {
        string.format("mw %08x=%08x", profile.mpu_rnr, region),
        string.format("mw %08x=00000000", profile.mpu_rlar),
        mpu_sync_command(),
    }
    local stage0_ok, stage0_error = stage0_exec_with_mpu(
        address + 1, commands, false, release_stage1)
    if stage0_error then
        stage0_mpu_release()
        restore_cave()
        return false
    end
    if not restore_cave() or not check_cave() then
        return false, nil, "stage-0 workspace restore failed"
    end
    local result = shell_word(profile.cave_result)
    if result == nil then
        return false, nil, "stage-1 result read failed"
    end
    if result == STAGE1_RESULT_SENTINEL then
        return false, nil, stage0_ok and "stage-1 entry was not observed"
            or "stage-1 command failed before entry"
    end
    if result == STAGE1_ENTRY_MARKER then
        return false, nil, "stage-1 entered but did not return"
    end
    if result >= 0x80000000 then result = result - 0x100000000 end
    return true, result
end

local function stage_result_error(result)
    if result <= -65536 and result >= -(65536 + 4095) then
        return string.format(
            "Supervisor /dev/canopus open verification failed errno=%d",
            -result - 65536)
    end
    if result <= -73728 and result >= -(73728 + 4095) then
        return string.format("Supervisor inode_reserve failed errno=%d",
            -result - 73728)
    end
    local errors = {
        [-3] = "Supervisor ELF buffer allocation failed",
        [-4] = "cannot open staged Supervisor ELF",
        [-5] = "cannot read staged Supervisor ELF",
        [-6] = "Supervisor ELF scratch allocation failed",
        [-10] = "stage-2 image allocation failed",
        [-11] = "cannot open staged stage-2 image",
        [-12] = "cannot read staged stage-2 image",
        [-13] = "stage-2 MPU region unavailable",
        [-14] = "stage-2 MPU configuration failed",
        [-101] = "Supervisor ELF is invalid",
        [-102] = "Supervisor ELF feature is unsupported",
        [-103] = "Supervisor runtime image allocation failed",
        [-104] = "Supervisor ELF relocation failed",
        [-105] = "Supervisor MPU finalization failed",
        [-106] = "Supervisor constructor table failed",
        [-200] = "Supervisor constructor was not observed",
        [-201] = "Supervisor firmware identity rejected",
        [-202] = "Supervisor initialization failed",
        [-203] = "Supervisor register-device hook is missing",
        [-204] = "Supervisor /dev/canopus registration failed",
    }
    return errors[result] or string.format("stage loader rc=%d", result)
end

local function release_allocation(address, free_callable)
    return call_mailbox(free_callable or profile.kmem_free, address, 0) ~= nil
end

local function release_region(region)
    if not run_sequence({
        string.format("mw %08x=%08x", profile.mpu_rnr, region),
        string.format("mw %08x=00000000", profile.mpu_rlar),
        mpu_sync_command(),
    }) then
        return false
    end
    return call_mailbox(profile.mpu_release, region, 0) ~= nil
end

local function cleanup_stage1(address, region)
    if not release_region(region) then return false end
    return release_allocation(address, profile.kmem_free)
end

-- Targets that expose the runtime MPU lease bitmap pick a free region for
-- stage 0 and reserve it while stage 1 allocates its own lease, so the two can
-- never collide. The original bitmap is restored after cleanup.
local stage0_bitmap_original
local function reserve_stage0_region()
    if type(profile.mpu_bitmap) ~= "number" then return true end
    local bitmap = shell_word(profile.mpu_bitmap)
    if type(bitmap) ~= "number" then return false, "MPU bitmap read failed" end
    for region = 0, profile.mpu_region_count - 1 do
        if (bitmap & (1 << region)) == 0 then
            profile.stage0_region = region
            stage0_bitmap_original = bitmap
            if not run(string.format("mw %08x=%08x", profile.mpu_bitmap,
                bitmap | (1 << region))) then
                return false, "MPU bitmap reservation failed"
            end
            return true
        end
    end
    return false, "no free MPU region"
end
local function release_stage0_region()
    if type(stage0_bitmap_original) ~= "number" then return true end
    local ok = run(string.format("mw %08x=%08x", profile.mpu_bitmap,
        stage0_bitmap_original))
    stage0_bitmap_original = nil
    return ok
end

-- Cave entry mode: stage 1 is written into the MPU-mapped cave and executed
-- directly. Stage 1 performs the Kmem/MPU/stage-2 work in C, so this path does
-- not depend on the firmware exec handler's Lua continuation ABI.
local function load_supervisor_cave()
    local stage1_source = read_all(stage1_resource, "r")
    local stage2 = read_all(stage2_resource, "rb")
    local supervisor = read_all(supervisor_resource, "rb")
    if type(stage1_source) ~= "string" or type(stage2) ~= "string"
        or type(supervisor) ~= "string" then
        return false, "missing Band 9 bootstrap resources"
    end
    local compiler = loadstring or load
    if type(compiler) ~= "function" then return false, "Lua compiler unavailable" end
    local compiled, chunk, compile_error = pcall(compiler, stage1_source)
    if not compiled then return false, tostring(chunk) end
    if type(chunk) ~= "function" then return false, tostring(compile_error) end
    local loaded, payload = pcall(chunk)
    if not loaded then return false, tostring(payload) end
    if type(payload) ~= "table" or type(payload.words) ~= "table"
        or type(payload.size) ~= "number" or payload.size > 0xE00 then
        return false, "invalid Band 9 stage-1 table"
    end
    run("mkdir /data/canopus")
    if not write_all(STAGE2_PATH, stage2) then
        return false, "cannot stage Band 9 stage-2"
    end
    if not write_all(SUPERVISOR_PATH, supervisor) then
        return false, "cannot stage Band 9 Supervisor"
    end
    if not check_cave() then return false, "stage-0 preflight mismatch" end
    local reserved, reserve_error = reserve_stage0_region()
    if not reserved then return false, reserve_error end
    local stage1_address = profile.cave + 0x100
    stage0_mpu_release()
    if not write_words(stage1_address, payload.words) then
        release_stage0_region()
        return false, "stage-1 cave write failed"
    end
    -- Preserve the NSH exec caller's LR across blx; the old tail's
    -- bx lr reused the blx return address and looped in the cave.
    local trampoline = {
        0x4803B510, 0x47984B03, 0x60104A01, 0xBF00BD10,
        profile.cave_result, stage1_address + 1,
    }
    stage0_mpu_release()
    if not write_words(profile.cave, trampoline) then
        release_stage0_region()
        return false, "stage-0 trampoline write failed"
    end
    local exec_ok = stage0_exec_with_mpu(nil, nil, false)
    release_stage0_region()
    local result = shell_word(profile.cave_result)
    if result == nil then return false, "stage-1 result read failed" end
    if result >= 0x80000000 then result = result - 0x100000000 end
    if not exec_ok and result == profile.cave_result then
        return false, "stage-0 exec parser rejected target"
    end
    if result ~= 0 then return false, stage_result_error(result) end
    return true
end

local function load_supervisor()
    if profile.entry_mode == "cave" then return load_supervisor_cave() end
    local stage1_source = read_all(stage1_resource, "r")
    local stage2 = read_all(stage2_resource, "rb")
    local supervisor = read_all(supervisor_resource, "rb")
    if type(stage1_source) ~= "string" or type(stage2) ~= "string"
        or type(supervisor) ~= "string" then
        return false, "missing Band 9 bootstrap resources"
    end
    local compiler = loadstring or load
    if type(compiler) ~= "function" then return false, "Lua compiler unavailable" end
    local compiled, chunk, compile_error = pcall(compiler, stage1_source)
    if not compiled then return false, tostring(chunk) end
    if type(chunk) ~= "function" then return false, tostring(compile_error) end
    local loaded, payload = pcall(chunk)
    if not loaded then return false, tostring(payload) end
    if type(payload) ~= "table" or type(payload.words) ~= "table"
        or type(payload.size) ~= "number" then
        return false, "invalid Band 9 stage-1 table"
    end
    -- `/data/canopus` does not exist on a clean device. Ignore mkdir's status:
    -- NSH reports failure when the directory already exists, but staging is still
    -- valid in that case and the following writes are authoritative.
    run("mkdir /data/canopus")
    run("mkdir /data/canopus/inbox")
    if not write_all(STAGE2_PATH, stage2) then
        return false, "cannot stage Band 9 stage-2"
    end
    if not write_all(SUPERVISOR_PATH, supervisor) then
        return false, "cannot stage Band 9 Supervisor"
    end
    local exec_size = math.floor((payload.size + 31) / 32) * 32
    local raw_allocation, allocation_error = call_mailbox(
        profile.kmem_malloc, exec_size + 31, 0)
    if not raw_allocation or raw_allocation == 0 then
        return false, "Band 9 stage-1 Kmem allocation failed: "
            .. tostring(allocation_error or ("result=" .. tostring(raw_allocation)))
    end
    local allocation = raw_allocation + 31
        - ((raw_allocation + 31) % 32)
    if allocation < raw_allocation or allocation % 32 ~= 0 then
        release_allocation(raw_allocation)
        return false, "Band 9 stage-1 alignment failed"
    end
    if not write_words(allocation, payload.words) then
        if not release_allocation(raw_allocation) then
            return false, "stage-1 write cleanup failed; reboot before retrying"
        end
        return false, "Band 9 stage-1 write failed"
    end
    local reserved, reserve_error = reserve_stage0_region()
    if not reserved then
        if not release_allocation(raw_allocation) then
            return false, "MPU reservation cleanup failed; reboot before retrying"
        end
        return false, reserve_error
    end
    local region = call_mailbox(profile.mpu_alloc, 0, 0)
    if not region or region >= profile.mpu_region_count then
        release_stage0_region()
        if not release_allocation(raw_allocation) then
            return false, "MPU failure cleanup failed; reboot before retrying"
        end
        return false, "Band 9 MPU region unavailable"
    end
    if region == profile.stage0_region then
        release_stage0_region()
        if not release_allocation(raw_allocation) then
            return false, "MPU collision cleanup failed; reboot before retrying"
        end
        return false, "Band 9 MPU region collides with stage-0 region"
    end
    local rbar = allocation + mpu_rbar_attr(profile.exec_access_attr)
    local rlar = allocation + exec_size - 32
        + mpu_rlar_attr(profile.exec_mem_attr)
    local executed, stage_result, execution_error = barrier_and_exec(
        allocation, region, rbar, rlar)
    local cleaned = cleanup_stage1(raw_allocation, region)
    release_stage0_region()
    if not cleaned then
        return false, "stage-1 cleanup failed; reboot before retrying"
    end
    if not executed then
        return false, execution_error or "Band 9 stage-1 execution failed"
    end
    if stage_result ~= 0 then return false, stage_result_error(stage_result) end
    return true
end

local function stage_manager_icon()
    local content = read_all(MANAGER_ICON_RESOURCE, "rb")
    -- lv_img_header_t: colour format in bits 0-4 (5 = true colour with alpha),
    -- width in bits 10-20, height in bits 21-31, then RGB565 + alpha pixels.
    if type(content) ~= "string" or #content < 5
        or content:byte(1) % 32 ~= 5 then
        return false, "missing or invalid manager_icon.bin"
    end
    local header = content:byte(1) + content:byte(2) * 0x100
        + content:byte(3) * 0x10000 + content:byte(4) * 0x1000000
    local width = (header // 0x400) % 0x800
    local height = (header // 0x200000) % 0x800
    if width < 1 or height < 1 or #content ~= 4 + width * height * 3 then
        return false, "manager_icon.bin size mismatch"
    end
    local output = io.open(MANAGER_ICON_PATH, "wb")
    if not output then
        if not run("mkdir /data/canopus") then
            return false, "cannot create /data/canopus"
        end
        output = io.open(MANAGER_ICON_PATH, "wb")
    end
    if not output then return false, "cannot stage Manager icon" end
    local write_ok, write_result = pcall(output.write, output, content)
    local close_ok, close_result = pcall(output.close, output)
    if not write_ok or write_result == nil or not close_ok or close_result == nil then
        return false, "Manager icon write failed"
    end
    if read_all(MANAGER_ICON_PATH, "rb") ~= content then
        return false, "Manager icon verification failed"
    end
    return true
end

local function bytes_to_words(content)
    if type(content) ~= "string" or #content ~= STATUS_SIZE then return nil end
    local words = {}
    for offset = 1, STATUS_SIZE, 4 do
        local a, b, c, d = content:byte(offset, offset + 3)
        words[#words + 1] = a + b * 0x100 + c * 0x10000 + d * 0x1000000
    end
    return words
end

local function signed32(value)
    if value >= 0x80000000 then return value - 0x100000000 end
    return value
end

local function u32le(raw, offset)
    return (string.unpack("<I4", raw, offset + 1))
end

-- One CPC2 request and its reply, kept together: /dev/canopus has a shared
-- result mailbox, so nothing may yield between the write and the read.
local function exchange(command, payload, reply_size)
    payload = payload or ""
    request_id = request_id + 1
    local request = string.pack("<I4I2I2I2I2I4I4I4I4I4I4", CPC2_MAGIC, CPC2_HEADER,
        1, CPC2_ABI_MAJOR, 0, CPC2_HEADER + #payload, command, request_id, 0, 0, #payload) .. payload
    local file = io.open(DEVICE_PATH, "wb")
    if not file then return nil, "cannot open /dev/canopus" end
    local write_ok, write_result, write_error = pcall(file.write, file, request)
    pcall(file.close, file)
    if not write_ok then return nil, "write: " .. tostring(write_error) end
    if write_result == nil then
        return nil, "write: " .. tostring(write_error or "rejected")
    end
    file = io.open(DEVICE_PATH, "rb")
    if not file then return nil, "cannot open /dev/canopus" end
    local reply = file:read(reply_size)
    file:close()
    if type(reply) ~= "string" or #reply ~= reply_size
        or u32le(reply, 0) ~= CPC2_MAGIC or u32le(reply, 16) ~= command
        or u32le(reply, 20) ~= request_id then
        return nil, string.format("supervisor reply ABI mismatch (want %d, got %s)",
            reply_size, type(reply) == "string" and #reply or type(reply))
    end
    return reply
end

local function device_error()
    local reply = exchange(CMD_QUERY_DEVICE, nil, CPC2_HEADER + 88) -- CQD1 payload: 88 bytes
    return reply and signed32(u32le(reply, CPC2_HEADER + 24)) or 0
end

local ERROR_HINTS = {
    [-21] = "内存不足：模块镜像过大，请缩小模块体积",
    [-22] = "模块启动失败，已自动回退到上一版本",
    [-25] = "模块连续崩溃，已被安全隔离并停用",
    [-11] = "注册表数据异常，已自动保护",
    [-6]  = "模块加载失败，请检查模块与设备固件是否兼容",
}

local function execute_step(command, arg0)
    local reply, message = exchange(command,
        command == CMD_INSTALL and string.pack("<I4", arg0 or 0) or nil, CPC2_HEADER)
    if not reply then return false, message end
    local result = u32le(reply, 28)
    if result ~= RESULT_COMPLETED then
        local err = device_error()
        local hint = ERROR_HINTS[err]
        return false, string.format("result=%d error=%d%s", result, err, hint and ("\n" .. hint) or "")
    end
    return true
end

-- Manager first, then restored modules, then module pages and launcher entries.
-- Register Manager first so the native Manager UI stays accessible even if a
-- third-party module fails activation during restore. Same table as upstream's
-- maintained installer: only the first two steps are critical.
local steps = {
    { command = CMD_INSTALL, arg0 = 0,
      progress = "注册管理器", critical = true },
    { command = CMD_INSTALL, arg0 = 2,
      progress = "发布桌面图标", critical = true },
    { command = CMD_RESTORE_AFTER_BOOT, arg0 = 0,
      progress = "加载已启用模块", critical = false },
    { command = CMD_INSTALL, arg0 = 1,
      progress = "注册模块页面", critical = false },
    { command = CMD_INSTALL, arg0 = 2,
      progress = "更新应用列表", critical = false },
}

-- The shared UI owns the status card. A bare set_status maps to a theme
-- by colour; ui.set_status(kind, title, sub) draws the theme icon with it.
-- The card holds one short line: a long message (a supervisor-rewrite notice is
-- 60 characters) wrapped to four lines and overflowed the 176x112 card. Keep the
-- first line, capped, on the card and send the whole text to the log.
local function card_title(text)
    local line = tostring(text)
    local cut = line:find("\n")
    if cut then line = line:sub(1, cut - 1) end
    if #line > 16 then line = line:sub(1, 15) .. "\u{2026}" end
    return line
end


-- Same checkpoint vocabulary as the upstream installer's log: it is what makes
-- the supervisor verification / environment load / icon staging visible between
-- the six INSTALL steps.
local function checkpoint(text, level)
    if ui ~= nil and ui.append_log ~= nil then ui.append_log(text, level or "info") end
end

local function set_status(text, color)
    if ui ~= nil and ui.set_status ~= nil then
        local kind = "info"
        if color == '#8ff0a4' then kind = "ok" end
        if color == '#ff9a9a' then kind = "err" end
        if color == '#ffd27a' or color == '#ffd166' then kind = "warn" end
        ui.set_status(kind, card_title(text), VERSION_LABEL)
        ui.append_log(text, kind == "info" and "info" or kind)
    end
end

local function finish_run(success, message)
    run_active = false
    operation = nil
    if success then primary_mode = "open" end
    set_status(message, success and '#8ff0a4' or '#ff9a9a')
    if ui ~= nil then
        if ui.set_log_busy ~= nil then ui.set_log_busy(false) end
        if ui.set_install_row ~= nil then
            ui.set_install_row(success and "打开 Canopus" or "重新安装", true)
        end
        if ui.set_clear_enabled ~= nil then ui.set_clear_enabled(true) end
    end
    if update_rows ~= nil then update_rows() end
end

-- One INSTALL step per timer tick. The steps block on /dev/canopus, so running
-- them in a loop inside the click handler left LVGL no chance to paint: the card
-- went straight from 未安装 to the final state and the log appeared only after
-- the run. Upstream drives its installer the same way (one checkpoint per tick).
local step_index = 0
local step_timer = nil

local function stop_step_timer()
    if step_timer ~= nil then
        local old = step_timer
        step_timer = nil
        pcall(old.delete, old)
    end
end

local function run_next_step()
    step_index = step_index + 1
    local step = steps[step_index]
    if step == nil then
        stop_step_timer()
        run_phase = #steps + 1
        finish_run(true, module_warning and "部分异常" or "运行中")
        if module_warning then
            checkpoint("部分非关键步骤存在警告，可进入管理器排查。", "warn")
        end
        checkpoint("安装完成，请从应用列表打开「Canopus 管理器」", "ok")
        return
    end
    run_phase = step_index
    set_status(step.progress)
    checkpoint("正在" .. step.progress)
    local ok, message = execute_step(step.command, step.arg0)
    if not ok then
        if step.critical then
            stop_step_timer()
            finish_run(false, "安装失败: " .. tostring(message) .. " 重启后重试")
        else
            -- non-critical: keep going, remember the warning like upstream
            module_warning = message
            checkpoint(step.progress .. "警告: " .. tostring(message), "warn")
        end
    else
        checkpoint(step.progress .. "完成", "ok")
    end
end

local function run_all_steps()
    run_active = true
    step_index = 0
    if ui ~= nil then
        if ui.set_log_busy ~= nil then ui.set_log_busy(true) end
        if ui.set_install_row ~= nil then ui.set_install_row("安装中…", false) end
        if ui.set_clear_enabled ~= nil then ui.set_clear_enabled(false) end
    end
    if type(lvgl.Timer) ~= "function" then
        while step_index < #steps do run_next_step() end
        return true
    end
    local created_ok, timer = pcall(lvgl.Timer, {
        period = 120, repeat_count = -1, paused = true,
        cb = function() pcall(run_next_step) end,
    })
    if not created_ok or timer == nil then
        while step_index < #steps do run_next_step() end
        return true
    end
    step_timer = timer
    pcall(timer.resume, timer)
    return true
end

local resources_available = select_target() and resources_ready()
if not resources_available then
    ui.set_status("err", "资源不可用", "安装包缺少 loader 资源")
    ui.set_install_row("安装 Canopus", false)
    ui.set_clear_enabled(false)
    ui.set_log_enabled(false)
end


local run_button
local function run_installer()
    clear_armed = false
    local device_version = build_prop_value("ro.build.version")
    if device_version and EXPECTED_VERSION ~= "" and device_version ~= EXPECTED_VERSION then
        set_status("固件版本不匹配，已阻止 Run\n设备: " .. tostring(device_version)
            .. "\n需要: " .. EXPECTED_VERSION
            .. "\n这是另一份 AP，地址全部不适用。", '#ff9a9a')
        return
    end
    if profile.device_status == "DEVICE_REJECTED" then
        set_status("LOAD blocked: stage-0 candidate rejected\n"
            .. "Select a replacement candidate before testing.", '#ff9a9a')
        return
    end
    if run_attempted then
        -- The Supervisor stays resident across page switches, so Run doubles
        -- as "open the Manager" once the install has run: 3.1.32 finishes
        -- every page ten seconds after the screen sleeps, and the page
        -- manager drops an app when its last page finishes, so OPEN_MANAGER
        -- has to re-register the Manager app before pushing its page.
        if supervisor_present() then
            local opened, open_error = execute_step(CMD_OPEN_MANAGER, 0)
            set_status(opened and "Manager opened"
                or ("Open failed: " .. tostring(open_error)),
                opened and '#8ff0a4' or '#ff9a9a')
        else
            set_status("Run can only be used once; reboot before retrying")
        end
        return
    end
    run_attempted = true
    -- Show the log before the blocking supervisor load: mw/exec does not return
    -- for a while, and the user should see that Run was accepted.
    if ui ~= nil and ui.open_log ~= nil then
        ui.open_log("正在安装", true)
        ui.append_log("Canopus " .. VERSION_LABEL, "dim")
        if ui.set_log_busy ~= nil then ui.set_log_busy(true) end
        if ui.set_install_row ~= nil then ui.set_install_row("安装中…", false) end
    end
    checkpoint("复核 Supervisor 文件")
    local valid, validation_error = verify_module_file(supervisor_resource)
    if not valid then
        set_status("LOAD failed: " .. tostring(validation_error), '#ff9a9a')
        return
    end
    -- Upgrade path: an installed Supervisor is resident and must not be
    -- re-executed, but the staged ELF on disk can be replaced. Write the new
    -- binary over supervisor.elf (the running one is already in RAM), then
    -- continue the normal step sequence; the new build takes effect after
    -- the next reboot. Compare sizes first: a size mismatch is certain and
    -- cheap; the SHA-256 comparison needs the framework helper and is not
    -- available in Lua, so equal-size updates need Clear Env + reinstall.
    -- Always rewrite the staged Supervisor when one is already installed. The
    -- resident copy runs from memory, so replacing the file is safe and the
    -- next boot picks it up; comparing sizes proved unreliable across builds.
    if supervisor_present() then
        local resource = read_all(supervisor_resource, "rb")
        if type(resource) ~= "string" or #resource < 1000 then
            set_status("Supervisor resource unreadable", '#ff9a9a')
            return
        end
        if not write_all(SUPERVISOR_PATH, resource) then
            set_status("Supervisor rewrite failed (file busy?)", '#ff9a9a')
            return
        end
        local check = read_all(SUPERVISOR_PATH, "rb")
        local written = type(check) == "string" and #check or 0
        set_status("Supervisor rewritten (" .. tostring(written) ..
            " bytes).\nReboot now; the new build starts on boot.", '#ffd166')
        return
    end
    checkpoint("检查运行环境是否已载入")
    if not supervisor_present() then
        checkpoint("正在载入运行环境 (mw/exec)")
        local loaded, load_error = load_supervisor()
        if not loaded or not supervisor_present() then
            set_status("LOAD failed: " .. tostring(load_error or "no /dev/canopus")
                .. "\nReboot before retrying.", '#ff9a9a')
            return
        end
        checkpoint("Supervisor 已就绪 (/dev/canopus)", "ok")
    else
        checkpoint("检测到 /dev/canopus 已存在，跳过载入", "ok")
    end
    checkpoint("准备管理器图标")
    local icon_ok, icon_error = stage_manager_icon()
    if not icon_ok then
        set_status("Run failed: " .. tostring(icon_error), '#ff9a9a')
        return
    end
    checkpoint("管理器图标已就绪", "ok")
    run_phase = 1
    set_status("Supervisor loaded; installing...")
    run_all_steps()
end


-- ===== shared installer UI ==================================================
-- Inlined verbatim from common/installer_ui.lua: the packaged face carries a
-- single main.lua, so the shared module cannot be required at runtime. Re-run
-- _work/reinline_ui.py after editing the common file, or the watchface keeps
-- the copy it was built with.
local installer_ui = (function()
-- Shared LuaLVGL installer UI for Canopus production watchfaces.
-- Matches Corona's home status card + HyperOS system action rows + a
-- KernelSU-style secondary scrollable log view.
local M = {}

local STATUS_THEMES = {
    idle = { bg = 0x676767, sub = 0xe2e2e2, asset = "status_idle.bin" },
    ok = { bg = 0x1da362, sub = 0xc6e8d8, asset = "status_ok.bin" },
    warn = { bg = 0xdf9725, sub = 0xf7e5c8, asset = "status_warn.bin" },
    err = { bg = 0xda593c, sub = 0xf6d5ce, asset = "status_err.bin" },
}

local LOG_STYLES = {
    info = { color = 0x7ec4ff, prefix = "> " },
    ok = { color = 0x5ce08d, prefix = "+ " },
    warn = { color = 0xffbd44, prefix = "! " },
    err = { color = 0xff6b6b, prefix = "x " },
    dim = { color = 0x9aa4b2, prefix = "- " },
    raw = { color = 0xd8dee9, prefix = "" },
}

local CLEAR_CONFIRM_MS = 4000

function M.create(lvgl, opts)
    opts = opts or {}
    local script_path = opts.script_path or SCRIPT_PATH or ""
    local width = lvgl.HOR_RES()
    local height = lvgl.VER_RES()
    local xwide = width >= 400
    local wide = width >= 300

    -- Band 9 / 9 NFC (192x490). Narrower than the shared narrow tier, whose
    -- 204-wide card and 92x97 icon do not fit. The status art is generated at
    -- exactly icon_w x icon_h (the firmware cannot scale v8 ARGB8888), so this
    -- table and the `band9` asset variant must stay in step.
    local layout = width < 204 and {
        header_h = 56, header_x = 0, header_y = 4, header_font = 24,
        card_w = 176, card_h = 104, card_gap_top = 8, card_gap_bottom = 10,
        row_w = 176, row_h = 56, row_gap = 10, row_radius = 20, row_font = 22,
        icon_w = 56, icon_h = 60, icon_x = 112, icon_y = 22,
        text_col_w = 98, text_x = 10, title_font = 24, title_y = 12, sub_font = 15, sub_y = 58,
        scroll_y = 64, scroll_h = 384, scroll_pad_x = 8, scroll_radius = 18, log_font = 12,
        back_w = 160, back_h = 46, back_y = 440, back_font = 18,
    } or (xwide and {
        header_h = 72, header_x = 45, header_mid = true, header_font = 32, clock_medium = false,
        card_w = 416, card_h = 120, card_gap_top = 0, card_gap_bottom = 8,
        row_w = 416, row_h = 84, row_gap = 8, row_radius = 32, row_font = 34,
        icon_w = 138, icon_h = 145, icon_x = 278, icon_y = -12,
        text_col_w = 258, text_x = 20, title_font = 36, title_y = 18, sub_font = 28, sub_y = 64,
        scroll_y = 72, scroll_h = 340, scroll_pad_x = 20, scroll_radius = 32, log_font = 22,
        back_w = 368, back_h = 72, back_y = 422, back_font = 30,
    } or (wide and {
        header_h = 56, header_x = 18, header_y = 10, header_font = 32,
        card_w = 324, card_h = 100, card_gap_top = 12, card_gap_bottom = 12,
        row_w = 324, row_h = 72, row_gap = 12, row_radius = 24, row_font = 28,
        icon_w = 138, icon_h = 145, icon_x = 186, icon_y = -7,
        text_col_w = 183, text_x = 14, title_font = 32, title_y = 12, sub_font = 22, sub_y = 54,
        scroll_y = 64, scroll_h = 336, scroll_pad_x = 12, scroll_radius = 20, log_font = 18,
        back_w = 324, back_h = 60, back_y = 408, back_font = 24,
    } or {
        header_h = 68, header_x = 0, header_y = 3, header_font = 24,
        card_w = 204, card_h = 100, card_gap_top = 18, card_gap_bottom = 14,
        row_w = 204, row_h = 74, row_gap = 12, row_radius = 24, row_font = 24,
        icon_w = 92, icon_h = 97, icon_x = 133, icon_y = 1,
        text_col_w = 134, text_x = 14, title_font = 30, title_y = 14, sub_font = 17, sub_y = 54,
        scroll_y = 74, scroll_h = 348, scroll_pad_x = 10, scroll_radius = 20, log_font = 14,
        back_w = 172, back_h = 58, back_y = 432, back_font = 20,
    }))

    local card_w = layout.card_w
    local card_h = layout.card_h
    local row_w = layout.row_w
    local row_h = layout.row_h
    local row_gap = layout.row_gap
    local card_x = math.floor((width - card_w) / 2)
    local row_x = math.floor((width - row_w) / 2)
    local header_h = layout.header_h
    local card_y = header_h + layout.card_gap_top
    local install_y = card_y + card_h + layout.card_gap_bottom
    local clear_y = install_y + row_h + row_gap
    local log_y = clear_y + row_h + row_gap

    local FLAG = lvgl.FLAG or {}
    local ALIGN = lvgl.ALIGN or {}
    local EVENT = lvgl.EVENT or {}

    local function make_font(size, medium)
        local name = medium and "MiSans-Medium" or "MiSans-Regular"
        local ok, f = pcall(lvgl.Font, name, size)
        if ok and f then return f end
        return lvgl.Font("MiSans-Regular", size)
    end

    local function pos(x, y)
        return { type = ALIGN.TOP_LEFT or 1, x_ofs = x, y_ofs = y }
    end

    -- Watchface containers must clear SCROLLABLE and add CLICKABLE + EVENT_BUBBLE
    -- so long-press gestures bubble up to the firmware watchface selector.
    local function enable_watchface_bubble(obj, clickable)
        if FLAG.SCROLLABLE then obj:clear_flag(FLAG.SCROLLABLE) end
        if clickable and FLAG.CLICKABLE then obj:add_flag(FLAG.CLICKABLE) end
        if FLAG.EVENT_BUBBLE then obj:add_flag(FLAG.EVENT_BUBBLE) end
    end

    local function bind_click(obj, fn)
        if EVENT.CLICKED and obj.onevent then
            obj:onevent(EVENT.CLICKED, function() fn() end)
        elseif obj.onClicked then
            obj:onClicked(function() fn() end)
        end
    end

    local clock_widgets = {}
    local clock_arc_digits = {}
    local clock_hour, clock_min = nil, nil
    if type(os) == "table" and type(os.date) == "function" then
        local ok_d, now = pcall(os.date, "*t")
        if ok_d and type(now) == "table" then
            clock_hour = tonumber(now.hour)
            clock_min = tonumber(now.min)
        end
    end

    local function format_clock()
        if clock_hour and clock_min then
            return string.format("%02d:%02d", clock_hour % 24, clock_min % 60)
        end
        return ""
    end

    local function refresh_clocks()
        local text = format_clock()
        for i = 1, #clock_widgets do
            clock_widgets[i]:set { text = text }
        end
        for i = 1, #clock_arc_digits do
            clock_arc_digits[i]:set { text = text:sub(i, i) }
        end
    end

    -- Build a HyperOS-aligned page header:
    -- XWide (REDMI Watch 6): 432x72 lvx_page_title with left title (x=45, Medium 32)
    -- and right timeview (x=-45, Regular 32), vertically centered.
    -- Wide (Band 10 Pro): left title (x=18, y=10, 32px) + right time (x=-18, y=10, 32px).
    -- Narrow (Band 11): top curved time along the pill arc + centered title (y=36, 26px).
    local function create_header(parent, title_text, bubble)
        local title_label, clock_obj
        if wide then
            if layout.header_mid then
                local header_box = lvgl.Object(parent, {
                    w = width, h = layout.header_h,
                    bg_color = 0x000000, bg_opa = lvgl.OPA(100),
                    border_width = 0, pad_all = 0, radius = 0,
                    align = pos(0, 0),
                })
                if bubble then
                    enable_watchface_bubble(header_box, true)
                elseif FLAG.SCROLLABLE then
                    header_box:clear_flag(FLAG.SCROLLABLE)
                end
                title_label = lvgl.Label(header_box, {
                    text_font = make_font(layout.header_font, true),
                    text = title_text,
                    text_color = 0xffffff,
                    align = { type = ALIGN.LEFT_MID or 7, x_ofs = layout.header_x, y_ofs = 0 },
                })
                clock_obj = lvgl.Label(header_box, {
                    text_font = make_font(layout.header_font, layout.clock_medium ~= false),
                    text = format_clock(),
                    text_color = 0xffffff,
                    align = { type = ALIGN.RIGHT_MID or 8, x_ofs = -layout.header_x, y_ofs = 0 },
                })
            else
                title_label = lvgl.Label(parent, {
                    text_font = make_font(layout.header_font, true),
                    text = title_text,
                    text_color = 0xffffff,
                    align = pos(layout.header_x, layout.header_y),
                })
                clock_obj = lvgl.Label(parent, {
                    text_font = make_font(layout.header_font, true),
                    text = format_clock(),
                    text_color = 0xffffff,
                    align = { type = ALIGN.TOP_RIGHT or 3, x_ofs = -layout.header_x, y_ofs = layout.header_y },
                })
            end
            clock_widgets[#clock_widgets + 1] = clock_obj
        else
            local text_align_center = (lvgl.TEXT_ALIGN and lvgl.TEXT_ALIGN.CENTER) or 2
            if width < 204 then
                -- Band 9: CurvedLabel 在这个固件上画不出正常字（设 text_font 花、
                -- 不设全空）。改用 5 个普通 Label 沿弧线摆 HH:MM（中间高、两边低）。
                local text0 = format_clock()
                for i = 1, 5 do
                    local d = i - 3
                    local lbl = lvgl.Label(parent, {
                        text_font = make_font(24, true),
                        text = text0:sub(i, i),
                        text_color = 0xffffff,
                        align = { type = ALIGN.TOP_MID or 2,
                                  x_ofs = d * 15,
                                  y_ofs = 3 + math.floor((d * d + 1) / 2) },
                    })
                    clock_arc_digits[#clock_arc_digits + 1] = lbl
                end
                clock_obj = clock_arc_digits[#clock_arc_digits - 2]
            elseif type(lvgl.CurvedLabel) == "function" then
                -- 按 MiWatchLuaWatchfaces 的 CurvedLabelTest 样例：只给
                -- align/bg_color/text_color/angle_start/angle_range/radius/text，
                -- 不设 text_font（设了会把字形画花）——用控件默认字体。
                clock_obj = lvgl.CurvedLabel(parent, {
                    radius = 84,
                    angle_start = 180,
                    angle_range = 180,
                    text_color = 0xffffff,
                    text = format_clock(),
                    align = { type = ALIGN.TOP_MID or 2, x_ofs = 0, y_ofs = 3 },
                })
            else
                clock_obj = lvgl.Label(parent, {
                    text_font = make_font(24, true),
                    text = format_clock(),
                    text_color = 0xffffff,
                    align = { type = ALIGN.TOP_MID or 2, x_ofs = 0, y_ofs = 3 },
                })
            end
            if width >= 204 then clock_widgets[#clock_widgets + 1] = clock_obj end
            clock_widgets[#clock_widgets + 1] = clock_obj
            title_label = lvgl.Label(parent, {
                text_font = make_font(26, true),
                text = title_text,
                text_color = 0xffffff,
                align = { type = ALIGN.TOP_MID or 2, x_ofs = 0, y_ofs = 36 },
            })
        end
        if bubble then
            enable_watchface_bubble(title_label, false)
            enable_watchface_bubble(clock_obj, false)
        else
            if FLAG.SCROLLABLE then title_label:clear_flag(FLAG.SCROLLABLE) end
            if FLAG.SCROLLABLE then clock_obj:clear_flag(FLAG.SCROLLABLE) end
        end
        if FLAG.CLICKABLE then clock_obj:clear_flag(FLAG.CLICKABLE) end
        return title_label
    end

    local rootbase = lvgl.Object(nil, {
        w = width, h = height,
        bg_color = 0x000000, bg_opa = lvgl.OPA(100),
        border_width = 0, pad_all = 0, radius = 0,
    })
    enable_watchface_bubble(rootbase, true)

    local home_page = lvgl.Object(rootbase, {
        w = width, h = height,
        bg_color = 0x000000, bg_opa = lvgl.OPA(100),
        border_width = 0, pad_all = 0, radius = 0,
        align = pos(0, 0),
    })
    enable_watchface_bubble(home_page, true)

    create_header(home_page, opts.title or "Canopus", true)

    -- Pure status display card matching Corona's home card (radius 32, clip_corner).
    local status_card = lvgl.Object(home_page, {
        w = card_w, h = card_h,
        bg_color = STATUS_THEMES.idle.bg, bg_opa = lvgl.OPA(100),
        border_width = 0, pad_all = 0, radius = 32,
        clip_corner = true,
        align = pos(card_x, card_y),
    })
    enable_watchface_bubble(status_card, true)

    local status_icon = nil
    if type(lvgl.Image) == "function" then
        status_icon = lvgl.Image(status_card, {
            w = layout.icon_w,
            h = layout.icon_h,
            align = pos(layout.icon_x, layout.icon_y),
        })
        if FLAG.SCROLLABLE then status_icon:clear_flag(FLAG.SCROLLABLE) end
        if FLAG.EVENT_BUBBLE then status_icon:add_flag(FLAG.EVENT_BUBBLE) end
        if FLAG.HIDDEN then status_icon:add_flag(FLAG.HIDDEN) end
    end

    local text_col_w = layout.text_col_w
    local status_title = lvgl.Label(status_card, {
        text_font = make_font(layout.title_font, true),
        text = "检查中",
        text_color = 0xffffff,
        w = text_col_w,
        align = pos(layout.text_x, layout.title_y),
    })
    enable_watchface_bubble(status_title, false)

    local status_sub = lvgl.Label(status_card, {
        text_font = make_font(layout.sub_font, true),
        text = "",
        text_color = STATUS_THEMES.idle.sub,
        w = text_col_w,
        align = pos(layout.text_x, layout.sub_y),
    })
    enable_watchface_bubble(status_sub, false)

    -- Single-line centered HyperOS action rows (#222222).
    local function create_action_row(y, title_text, title_color)
        local row = lvgl.Object(home_page, {
            w = row_w, h = row_h,
            bg_color = 0x222222, bg_opa = lvgl.OPA(100),
            border_width = 0, pad_all = 0, radius = layout.row_radius,
            align = pos(row_x, y),
        })
        enable_watchface_bubble(row, true)
        local title_label = lvgl.Label(row, {
            text_font = make_font(layout.row_font, true),
            text = title_text,
            text_color = title_color,
            align = ALIGN.CENTER or 0,
        })
        enable_watchface_bubble(title_label, false)
        return {
            obj = row,
            title = title_label,
            default_color = title_color,
            enabled = true,
        }
    end

    local install_row = create_action_row(install_y, "安装 Canopus", 0xffffff)
    local clear_row = create_action_row(clear_y, "清理环境", 0xff5c5c)
    local log_row = create_action_row(log_y, "查看日志", 0xffffff)
    log_row.enabled = false
    log_row.title:set { text_color = 0x666666 }

    -- Clear confirmation state lives strictly on clear_row (never alters status_card)
    -- and auto-disarms after CLEAR_CONFIRM_MS to prevent stale destructive arming.
    local clear_armed = false
    local clear_timer = nil

    local function cancel_clear_timer()
        if clear_timer then
            local old = clear_timer
            clear_timer = nil
            pcall(old.delete, old)
        end
    end

    local function disarm_clear()
        cancel_clear_timer()
        clear_armed = false
        clear_row.obj:set { bg_color = 0x222222 }
        clear_row.title:set {
            text = "清理环境",
            text_color = clear_row.enabled and clear_row.default_color or 0x666666,
        }
    end

    local function arm_clear()
        cancel_clear_timer()
        clear_armed = true
        clear_row.obj:set { bg_color = 0x3b2316 }
        clear_row.title:set { text = "再次点击确认", text_color = 0xffbd44 }
        if type(lvgl.Timer) == "function" then
            local ok, created = pcall(lvgl.Timer, {
                period = CLEAR_CONFIRM_MS,
                repeat_count = 1,
                cb = function()
                    clear_timer = nil
                    if clear_armed then disarm_clear() end
                end,
            })
            if ok and created then clear_timer = created end
        end
    end

    bind_click(install_row.obj, function()
        if clear_armed then
            disarm_clear()
            return
        end
        if install_row.enabled and opts.on_install then opts.on_install() end
    end)

    bind_click(clear_row.obj, function()
        if not clear_row.enabled then return end
        if not clear_armed then
            arm_clear()
            return
        end
        disarm_clear()
        if opts.on_clear then opts.on_clear() end
    end)

    bind_click(status_card, function()
        if clear_armed then disarm_clear() end
    end)

    -- Secondary scrollable log page (KernelSU-style live console).
    local log_page = lvgl.Object(rootbase, {
        w = width, h = height,
        bg_color = 0x000000, bg_opa = lvgl.OPA(100),
        border_width = 0, pad_all = 0, radius = 0,
        align = pos(0, 0),
    })
    if FLAG.SCROLLABLE then log_page:clear_flag(FLAG.SCROLLABLE) end
    if FLAG.HIDDEN then log_page:add_flag(FLAG.HIDDEN) end

    local log_title = create_header(log_page, "安装日志", false)

    local scroll_y = layout.scroll_y
    local scroll_h = layout.scroll_h
    local scroll_pad_x = layout.scroll_pad_x
    local log_scroll = lvgl.Object(log_page, {
        w = row_w, h = scroll_h,
        bg_color = 0x121212, bg_opa = lvgl.OPA(100),
        border_width = 0, radius = layout.scroll_radius, clip_corner = true,
        pad_top = 10, pad_bottom = 14,
        pad_left = scroll_pad_x, pad_right = scroll_pad_x,
        pad_row = 4,
        align = pos(row_x, scroll_y),
        flex = {
            flex_direction = "column",
            flex_wrap = "nowrap",
            justify_content = "flex-start",
            align_items = "flex-start",
        },
    })
    if FLAG.SCROLLABLE then log_scroll:add_flag(FLAG.SCROLLABLE) end
    for _, name in ipairs({ "SCROLL_CHAIN", "SCROLL_CHAIN_VER", "SCROLL_CHAIN_HOR",
                            "EVENT_BUBBLE", "GESTURE_BUBBLE" }) do
        if FLAG[name] then log_scroll:clear_flag(FLAG[name]) end
    end

    local back_w = layout.back_w
    local back_h = layout.back_h
    local back_y = layout.back_y
    local log_back_btn = lvgl.Object(log_page, {
        w = back_w, h = back_h,
        bg_color = 0x222222, bg_opa = lvgl.OPA(100),
        border_width = 0, pad_all = 0, radius = math.floor(back_h / 2),
        align = pos(math.floor((width - back_w) / 2), back_y),
    })
    if FLAG.SCROLLABLE then log_back_btn:clear_flag(FLAG.SCROLLABLE) end
    if FLAG.CLICKABLE then log_back_btn:add_flag(FLAG.CLICKABLE) end
    local log_back_label = lvgl.Label(log_back_btn, {
        text_font = make_font(layout.back_font, true),
        text = "返回",
        text_color = 0xffffff,
        align = ALIGN.CENTER or 0,
    })
    if FLAG.SCROLLABLE then log_back_label:clear_flag(FLAG.SCROLLABLE) end

    local log_lines = {}
    local log_busy = false
    local log_has_entries = false
    local log_font = make_font(layout.log_font, false)
    local log_inner_w = row_w - scroll_pad_x * 2

    local function show_home()
        if FLAG.HIDDEN then
            log_page:add_flag(FLAG.HIDDEN)
            home_page:clear_flag(FLAG.HIDDEN)
        end
    end

    local function show_log(title_text)
        if title_text then log_title:set { text = tostring(title_text) } end
        if FLAG.HIDDEN then
            home_page:add_flag(FLAG.HIDDEN)
            log_page:clear_flag(FLAG.HIDDEN)
        end
    end

    bind_click(log_back_btn, function()
        if log_busy then return end
        show_home()
    end)

    bind_click(log_row.obj, function()
        if clear_armed then
            disarm_clear()
            return
        end
        if log_row.enabled and log_has_entries then show_log() end
    end)

    local function sync_log_row()
        local active = log_row.enabled and log_has_entries
        log_row.title:set { text_color = active and log_row.default_color or 0x666666 }
    end

    local delete_callbacks = { cancel_clear_timer }
    if EVENT.DELETE and rootbase.onevent then
        rootbase:onevent(EVENT.DELETE, function()
            for i = 1, #delete_callbacks do
                pcall(delete_callbacks[i])
            end
        end)
    end

    local api = {
        rootbase = rootbase,
        wide = wide,
    }

    function api.set_status(kind, title_text, sub_text)
        local theme = STATUS_THEMES[kind] or STATUS_THEMES.idle
        status_card:set { bg_color = theme.bg }
        status_title:set { text = tostring(title_text or "") }
        status_sub:set { text = tostring(sub_text or ""), text_color = theme.sub }
        if status_icon then
            if theme.asset then
                status_icon:set_src(script_path .. theme.asset)
                if FLAG.HIDDEN then status_icon:clear_flag(FLAG.HIDDEN) end
            else
                if FLAG.HIDDEN then status_icon:add_flag(FLAG.HIDDEN) end
            end
        end
    end

    function api.set_install_row(title_text, enabled)
        if title_text then install_row.title:set { text = tostring(title_text) } end
        if enabled ~= nil then
            install_row.enabled = enabled and true or false
            install_row.title:set {
                text_color = install_row.enabled and install_row.default_color or 0x666666,
            }
        end
    end

    function api.set_clear_enabled(enabled)
        clear_row.enabled = enabled and true or false
        if not clear_row.enabled and clear_armed then
            disarm_clear()
        elseif not clear_armed then
            clear_row.obj:set { bg_color = 0x222222 }
            clear_row.title:set {
                text = "清理环境",
                text_color = clear_row.enabled and clear_row.default_color or 0x666666,
            }
        end
    end

    function api.set_log_enabled(enabled)
        log_row.enabled = enabled and true or false
        sync_log_row()
    end

    function api.open_log(title_text, reset)
        if clear_armed then disarm_clear() end
        if reset then
            for i = 1, #log_lines do
                if log_lines[i].delete then pcall(log_lines[i].delete, log_lines[i]) end
            end
            log_lines = {}
            log_has_entries = false
            sync_log_row()
        end
        show_log(title_text)
    end

    function api.set_log_title(title_text)
        log_title:set { text = tostring(title_text or "") }
    end

    function api.set_log_busy(busy)
        log_busy = busy and true or false
        if log_busy then
            log_back_btn:set { bg_color = 0x1a1a1a }
            log_back_label:set { text = "执行中，请勿熄屏", text_color = 0x777777 }
            if FLAG.CLICKABLE then log_back_btn:clear_flag(FLAG.CLICKABLE) end
        else
            log_back_btn:set { bg_color = 0x222222 }
            log_back_label:set { text = "返回首页", text_color = 0xffffff }
            if FLAG.CLICKABLE then log_back_btn:add_flag(FLAG.CLICKABLE) end
        end
    end

    function api.append_log(text, level)
        local style = LOG_STYLES[level or "raw"] or LOG_STYLES.raw
        local line = lvgl.Label(log_scroll, {
            w = log_inner_w,
            text_font = log_font,
            text = style.prefix .. tostring(text or ""),
            text_color = style.color,
        })
        if FLAG.SCROLLABLE then line:clear_flag(FLAG.SCROLLABLE) end
        log_lines[#log_lines + 1] = line
        log_has_entries = true
        sync_log_row()
        if line.scroll_to_view then pcall(line.scroll_to_view, line, false) end
    end

    function api.has_logs()
        return log_has_entries
    end

    function api.on_delete(fn)
        if type(fn) == "function" then
            delete_callbacks[#delete_callbacks + 1] = fn
        end
    end

    -- Subscribe to firmware dataman clock feeds so the top status bar stays in sync.
    -- Firmware dataman_update_cb delivers float feeds as Q24.8 fixed-point integers
    -- ((int_part << 8) | round(frac * 256)) and 0x7fffffff when invalid.
    local function decode_dataman_clock(val, max_val)
        local n = tonumber(val)
        if not n or n < 0 or n == 0x7fffffff then return nil end
        local decoded = math.floor(n / 256)
        if decoded > max_val then return nil end
        return decoded
    end

    local ok_dm, dataman = pcall(require, "dataman")
    if ok_dm and type(dataman) == "table" and type(dataman.subscribe) == "function" then
        pcall(dataman.subscribe, "timeHour", rootbase, function(_, val)
            local h = decode_dataman_clock(val, 23)
            if h then
                clock_hour = h
                refresh_clocks()
            end
        end)
        pcall(dataman.subscribe, "timeMinute", rootbase, function(_, val)
            local m = decode_dataman_clock(val, 59)
            if m then
                clock_min = m
                refresh_clocks()
            end
        end)
    end

    return api
end
    return M
end)()

-- Upstream's maintained installer state machine (Band 11 / redmi-watch).
local function primary_label()
    if primary_mode == "open" then return "打开 Canopus" end
    return "安装 Canopus"
end

function update_rows()
    local ready = operation == nil and resources_available
    ui.set_install_row(primary_label(), ready and primary_mode ~= "disabled")
    ui.set_clear_enabled(ready)
    ui.set_log_enabled(ready)
end

function click_install()
    if operation or not resources_available or primary_mode == "disabled" then return end
    if primary_mode == "open" then
        local opened, open_error = execute_step(CMD_OPEN_MANAGER, 0)
        if not opened then
            ui.set_status("err", "打开失败", tostring(open_error))
        end
        return
    end
    module_warning = nil
    operation = "run"
    update_rows()
    local ok, message = pcall(run_installer)
    if not ok then
        operation = nil
        ui.set_status("err", "执行失败", "查看日志")
        ui.append_log(tostring(message), "err")
        update_rows()
    end
end

ui = installer_ui.create(lvgl, {
    title = "Canopus",
    script_path = SCRIPT_PATH,
    on_install = click_install,
    on_clear = function()
        if run_active then
            ui.set_status("warn", "运行中", "重启后再清理")
            return
        end
        local ok, message = pcall(function()
            if run("rm -rf /data/canopus") then
                ui.set_status("ok", "已清理", "重启后再 Run")
            else
                ui.set_status("err", "清理失败", "查看日志")
            end
        end)
        if not ok then ui.set_status("err", "清理失败", tostring(message)) end
    end,
    on_log = function()
        ui.open_log("安装日志", not ui.has_logs())
    end,
})

-- Startup state, the official signal: /dev/canopus exists while the supervisor
-- is loaded (supervisor_present()). primary_mode decides what the row does.
if not resources_available then
    primary_mode = "disabled"
    ui.set_status("err", "固件不支持", EXPECTED_VERSION or "未知版本")
elseif supervisor_present() then
    primary_mode = "open"
    ui.set_status("ok", "运行中", VERSION_LABEL)
else
    primary_mode = "install"
    ui.set_status("idle", "未安装", VERSION_LABEL)
end
update_rows()

ui.on_delete(function()
    stop_step_timer()
    operation = nil
end)

if AUTORUN then
    operation = "run"
    update_rows()
    run_installer()
end
