#include "commands.h"

#include <SDL_image.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "file_util.h"
#include "screenshot_converter.h"
#include "util/parsing.h"
#include "xbox/debugger/debugger_xbox_interface.h"
#include "xbox/debugger/xbdm_debugger.h"
#include "xboxkrnl/xboxdef.h"

static void SendAndPrintMessage(
    XBOXInterface& interface,
    const std::shared_ptr<RDCPProcessedRequest>& request, std::ostream& out) {
  interface.SendCommandSync(request);
  out << *request << std::endl;
}

Command::Result CommandBreak::operator()(XBOXInterface& interface,
                                         const ArgParser& initial_args,
                                         std::ostream& out) {
  ArgParser args;
  ArgParser conditional_args;
  bool has_conditional = initial_args.SplitAt(args, conditional_args, "if");

  auto maybe_parser = args.ExtractSubcommand();
  if (!maybe_parser.has_value()) {
    PrintUsage();
    return HANDLED;
  }
  auto& parser = *maybe_parser;

  if (!parser.HasCommand()) {
    PrintUsage();
    return HANDLED;
  }

  if (parser.IsCommand("start")) {
    if (has_conditional) {
      out << "Conditional statements may not be provided for `start` "
             "breakpoints.";
      PrintUsage();
      return HANDLED;
    }
    SendAndPrintMessage(interface, std::make_shared<BreakAtStart>(), out);
    return HANDLED;
  }

  if (parser.IsCommand("clearall")) {
    if (has_conditional) {
      out << "Conditional statements may not be provided for `clearall`";
      PrintUsage();
      return HANDLED;
    }
    SendAndPrintMessage(interface, std::make_shared<BreakClearAll>(), out);
    return HANDLED;
  }

  bool clear = parser.ShiftPrefixModifier('-');

  auto UpdateCondition = [&interface, &conditional_args, &out, has_conditional](
                             XBDMDebugger::BreakpointType mode,
                             uint32_t address, bool clear) {
    GET_DEBUGGERXBOXINTERFACE(interface, dbg_iface);

    auto debugger = dbg_iface.Debugger();
    if (!debugger) {
      if (!clear && has_conditional) {
        out << "Warning: Debugger not attached, condition not registered."
            << std::endl;
      }
      return;
    }

    if (clear) {
      debugger->RemoveBreakpointCondition(mode, address);
    } else if (has_conditional) {
      debugger->SetBreakpointCondition(mode, address,
                                       conditional_args.Flatten());
    }
  };

  if (parser.IsCommand("a", "addr", "Address")) {
    uint32_t address;
    if (!parser.Parse(0, address)) {
      out << "Missing required Address argument." << std::endl;
      PrintUsage();
      return HANDLED;
    }
    UpdateCondition(XBDMDebugger::BreakpointType::BREAKPOINT, address, clear);
    SendAndPrintMessage(interface,
                        std::make_shared<BreakAddress>(address, clear), out);
    return HANDLED;
  }

  if (parser.IsCommand("r", "read")) {
    uint32_t address;
    if (!parser.Parse(0, address)) {
      out << "Missing required Address argument." << std::endl;
      PrintUsage();
      return HANDLED;
    }
    int32_t size = 4;
    parser.Parse(1, size);
    UpdateCondition(XBDMDebugger::BreakpointType::READ_WATCH, address, clear);
    SendAndPrintMessage(
        interface, std::make_shared<BreakOnRead>(address, size, clear), out);
    return HANDLED;
  }

  if (parser.IsCommand("w", "write")) {
    uint32_t address;
    if (!parser.Parse(0, address)) {
      out << "Missing required Address argument." << std::endl;
      PrintUsage();
      return HANDLED;
    }
    int32_t size = 4;
    parser.Parse(1, size);
    UpdateCondition(XBDMDebugger::BreakpointType::WRITE_WATCH, address, clear);
    SendAndPrintMessage(
        interface, std::make_shared<BreakOnWrite>(address, size, clear), out);
    return HANDLED;
  }

  if (parser.IsCommand("e", "exec", "execute")) {
    uint32_t address;
    if (!parser.Parse(0, address)) {
      out << "Missing required Address argument." << std::endl;
      PrintUsage();
      return HANDLED;
    }
    int32_t size = 1;
    parser.Parse(1, size);
    UpdateCondition(XBDMDebugger::BreakpointType::EXECUTE_WATCH, address,
                    clear);
    SendAndPrintMessage(
        interface, std::make_shared<BreakOnExecute>(address, size, clear), out);
    return HANDLED;
  }

  out << "Invalid mode " << *args.begin() << std::endl;
  PrintUsage();
  return HANDLED;
}

Command::Result CommandBye::operator()(XBOXInterface& interface,
                                       const ArgParser&, std::ostream& out) {
  SendAndPrintMessage(interface, std::make_shared<Bye>(), out);
  return HANDLED;
}

Command::Result CommandContinue::operator()(XBOXInterface& interface,
                                            const ArgParser& args,
                                            std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    out << "Missing required thread_id argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  bool exception = false;
  args.Parse(1, exception);

  SendAndPrintMessage(interface,
                      std::make_shared<Continue>(thread_id, exception), out);
  return HANDLED;
}

Command::Result CommandDebugOptions::operator()(XBOXInterface& interface,
                                                const ArgParser& args,
                                                std::ostream& out) {
  if (args.empty()) {
    SendAndPrintMessage(interface, std::make_shared<GetDebugOptions>(), out);
    return HANDLED;
  }

  bool enable_crashdump = args.ArgExists("c", "crashdump");
  bool enable_dcptrace = args.ArgExists("d", "dpctrace");
  SendAndPrintMessage(
      interface,
      std::make_shared<SetDebugOptions>(enable_crashdump, enable_dcptrace),
      out);
  return HANDLED;
}

Command::Result CommandDebugger::operator()(XBOXInterface& interface,
                                            const ArgParser& args,
                                            std::ostream& out) {
  bool disable = args.ArgExists("d", "disable", "off");
  SendAndPrintMessage(interface, std::make_shared<Debugger>(disable), out);
  return HANDLED;
}

// Command::Result CommandDebugMode::operator()(
//     XBOXInterface &interface, const std::vector<std::string> &args) {
//   SendAndPrintMessage(interface, std::make_shared<DebugMode>());
//   return HANDLED;
// }

Command::Result CommandDedicate::operator()(XBOXInterface& interface,
                                            const ArgParser& args,
                                            std::ostream& out) {
  if (args.empty()) {
    SendAndPrintMessage(interface, std::make_shared<Dedicate>(nullptr), out);
  } else {
    SendAndPrintMessage(interface,
                        std::make_shared<Dedicate>(args.begin()->c_str()), out);
  }
  return HANDLED;
}

Command::Result CommandDelete::operator()(XBOXInterface& interface,
                                          const ArgParser& args,
                                          std::ostream& out) {
  std::string path;
  if (!args.Parse(0, path)) {
    out << "Missing required path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  path = EnsureXFATStylePath(path);
  bool recursive = args.ArgExists("-r");
  if (recursive) {
    bool exists;
    bool is_directory;
    if (CheckRemotePath(interface, path, exists, is_directory, out) &&
        is_directory) {
      DeleteRecursively(interface, path, out);
      return HANDLED;
    }
  }

  SendAndPrintMessage(interface, std::make_shared<Delete>(path, recursive),
                      out);
  return HANDLED;
}

Command::Result CommandEnablePerfCounters::operator()(XBOXInterface& interface,
                                                      const ArgParser& args,
                                                      std::ostream& out) {
  SendAndPrintMessage(interface, std::make_shared<EnableGPUCounter>(true), out);
  return HANDLED;
}

Command::Result CommandDisablePerfCounters::operator()(XBOXInterface& interface,
                                                       const ArgParser& args,
                                                       std::ostream& out) {
  SendAndPrintMessage(interface, std::make_shared<EnableGPUCounter>(false),
                      out);
  return HANDLED;
}

Command::Result CommandDirList::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  std::string path;
  if (!args.Parse(0, path)) {
    out << "Missing required path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  path = EnsureXFATStylePath(path);

  // Prevent access denied errors when trying to list the base of a drive path.
  if (path.back() == ':') {
    path.push_back('\\');
  }

  std::list<DirList::Entry> directories;
  std::list<DirList::Entry> files;
  if (!FetchDirectoryEntries(interface, path, directories, files, out)) {
    return HANDLED;
  }
  auto comparator = [](const DirList::Entry& a, const DirList::Entry& b) {
    return boost::algorithm::to_lower_copy(a.name) <
           boost::algorithm::to_lower_copy(b.name);
  };
  directories.sort(comparator);
  files.sort(comparator);

  for (auto& entry : directories) {
    out << "           " << entry.name << "\\" << std::endl;
  }
  for (auto& entry : files) {
    out << std::setw(10) << entry.filesize << " " << entry.name << std::endl;
  }

  return HANDLED;
}

Command::Result CommandDebugMonitorVersion::operator()(XBOXInterface& interface,
                                                       const ArgParser& args,
                                                       std::ostream& out) {
  auto request = std::make_shared<DebugMonitorVersion>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << request->version << std::endl;
  }
  return HANDLED;
}

Command::Result CommandDriveFreeSpace::operator()(XBOXInterface& interface,
                                                  const ArgParser& args,
                                                  std::ostream& out) {
  std::string drive_letter;
  if (!args.Parse(0, drive_letter)) {
    out << "Missing required drive_letter argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  auto request = std::make_shared<DriveFreeSpace>(drive_letter);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << "total: " << request->total_bytes
        << " total free: " << request->free_bytes
        << " free to caller: " << request->free_to_caller << std::endl;
  }
  return HANDLED;
}

Command::Result CommandDriveList::operator()(XBOXInterface& interface,
                                             const ArgParser& args,
                                             std::ostream& out) {
  auto request = std::make_shared<DriveList>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto& letter : request->drives) {
      out << letter << std::endl;
    }
  }

  return HANDLED;
}

Command::Result CommandGetChecksum::operator()(XBOXInterface& interface,
                                               const ArgParser& args,
                                               std::ostream& out) {
  int address;
  int length;
  int block_size;
  if (!args.Parse(0, address)) {
    out << "Missing required Address argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  if (!args.Parse(1, length)) {
    out << "Missing required length argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  if (!args.Parse(2, block_size)) {
    out << "Missing required block_size argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  if (address & 0x07) {
    out << "Address must be evenly divisible by 8." << std::endl;
    return HANDLED;
  }
  if (length & 0x07) {
    out << "length must be evenly divisible by 8." << std::endl;
    return HANDLED;
  }
  if (block_size & 0x07) {
    out << "block_size must be evenly divisible by 8." << std::endl;
    return HANDLED;
  }

  auto request = std::make_shared<GetChecksum>(address, length, block_size);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto& checksum : request->checksums) {
      out << std::hex << std::setfill('0') << std::setw(8) << checksum
          << std::dec << std::endl;
    }
  }

  return Command::HANDLED;
}

Command::Result CommandGetContext::operator()(XBOXInterface& interface,
                                              const ArgParser& args,
                                              std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    out << "Missing required thread_id argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  bool enable_control = true;
  bool enable_integer = true;
  bool enable_floatingpoint = true;

  if (args.size() > 1) {
    enable_control = args.ArgExists("control", "c");
    enable_integer = args.ArgExists("integer", "int", "i");
    enable_floatingpoint = args.ArgExists("float", "fp", "f");
  }

  auto request = std::make_shared<GetContext>(
      thread_id, enable_control, enable_integer, enable_floatingpoint);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << request->context << std::endl;
  }
  return HANDLED;
}

Command::Result CommandGetExtContext::operator()(XBOXInterface& interface,
                                                 const ArgParser& args,
                                                 std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    out << "Missing required thread_id argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  auto request = std::make_shared<GetExtContext>(thread_id);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << request->context << std::endl;
  }
  return HANDLED;
}

Command::Result CommandGetFile::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  std::string path;
  if (!args.Parse(0, path)) {
    out << "Missing required path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  path = EnsureXFATStylePath(path);

  bool exists;
  bool is_directory;
  if (!CheckRemotePath(interface, path, exists, is_directory, out)) {
    return HANDLED;
  }

  if (!exists) {
    out << "No such file." << std::endl;
    return HANDLED;
  }

  std::string local_path_str;
  std::filesystem::path local_path;
  if (!args.Parse(1, local_path_str)) {
    std::string portable_path = path;
    std::replace(portable_path.begin(), portable_path.end(), '\\', '/');
    local_path = std::filesystem::path(portable_path).filename();
  } else {
    local_path = local_path_str;
  }

  if (is_directory) {
    out << "Recursively fetching files from " << path << std::endl;
    std::error_code err;
    std::filesystem::create_directories(local_path, err);
    SaveDirectory(interface, path, local_path, out);
  } else {
    std::filesystem::path parent_dir = local_path.parent_path();
    if (!parent_dir.empty()) {
      std::error_code err;
      std::filesystem::create_directories(parent_dir, err);
    }
    if (SaveFile(interface, path, local_path, out)) {
      out << path << " -> " << local_path << std::endl;
    }
  }

  return HANDLED;
}

Command::Result CommandGetFileAttributes::operator()(XBOXInterface& interface,
                                                     const ArgParser& args,
                                                     std::ostream& out) {
  std::string path;
  if (!args.Parse(0, path)) {
    out << "Missing required path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  path = EnsureXFATStylePath(path);

  auto request = std::make_shared<GetFileAttributes>(path);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << "Size: " << request->filesize << " ";
    for (auto& f : request->flags) {
      out << f << " ";
    }
    out << std::endl;
  }
  return HANDLED;
}

Command::Result CommandGetMem::operator()(XBOXInterface& interface,
                                          const ArgParser& args,
                                          std::ostream& out) {
  uint32_t address;
  uint32_t size;

  auto result = args.Parse(0, address, interface.GetExpressionParser());
  if (!result) {
    if (result == ArgParser::ArgType::SYNTAX_ERROR) {
      out << "Syntax error " << result.message << std::endl;
    } else {
      out << "Missing required address argument." << std::endl;
    }
    PrintUsage();
    return HANDLED;
  }

  result = args.Parse(1, size, interface.GetExpressionParser());
  if (!result) {
    if (result == ArgParser::ArgType::SYNTAX_ERROR) {
      out << "Syntax error " << result.message << std::endl;
    } else {
      out << "Missing required size argument." << std::endl;
    }
    PrintUsage();
    return HANDLED;
  }

  std::string render_mode;
  if (!args.Parse(2, render_mode)) {
    render_mode = "b";
  }

  std::string output_file;
  int bytes_per_element = 1;
  if (render_mode == "b" || render_mode == "byte") {
    bytes_per_element = 1;
  } else if (render_mode == "w" || render_mode == "word") {
    bytes_per_element = 2;
  } else if (render_mode == "d" || render_mode == "dword") {
    bytes_per_element = 4;
  } else if (render_mode == "bin" || render_mode == "binary") {
    if (!args.Parse(3, output_file)) {
      out << "Missing output file for 'binary' rendering mode" << std::endl;
      return HANDLED;
    }
  } else {
    out << "Invalid render mode " << render_mode << std::endl;
    return HANDLED;
  }

  auto request = std::make_shared<GetMemBinary>(address, size);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    if (output_file.empty()) {
      int count = 0;
      auto it = request->data.begin();

      out << std::hex << std::setfill('0');
      while (it != request->data.end()) {
        uint32_t val = 0;
        int remaining = std::distance(it, request->data.end());
        int current_element_size = std::min(bytes_per_element, remaining);

        for (int i = 0; i < current_element_size; ++i) {
          val |= (*it++) << (i * 8);
        }

        out << std::setw(current_element_size * 2) << val << " ";

        if (count && (count % (32 / bytes_per_element)) == 0) {
          out << std::endl;
        }
        ++count;
      }
      out << std::dec << std::endl;
    } else {
      std::filesystem::path target_path{output_file};
      if (target_path.has_parent_path()) {
        std::error_code ec;
        // NOTE: Intentionally restrict creation to a single subdir.
        std::filesystem::create_directory(target_path.parent_path(), ec);
        if (ec) {
          out << "Failed to create target directory " << target_path << " "
              << ec << std::endl;
          return HANDLED;
        }
      }

      std::ofstream ofs(target_path, std::ios::binary);
      if (!ofs) {
        out << "Failed to open " << target_path << " for writing" << std::endl;
        return HANDLED;
      }

      ofs.write(reinterpret_cast<const char*>(request->data.data()),
                request->data.size());
      out << "Wrote " << request->data.size() << " bytes to " << target_path
          << std::endl;
    }
  }

  return HANDLED;
}

Command::Result CommandGetProcessID::operator()(XBOXInterface& interface,
                                                const ArgParser& args,
                                                std::ostream& out) {
  auto request = std::make_shared<GetProcessID>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << std::hex << std::setfill('0') << std::setw(8) << request->process_id
        << std::dec << std::endl;
  }
  return HANDLED;
}

Command::Result CommandGetUtilityDriveInfo::operator()(XBOXInterface& interface,
                                                       const ArgParser& args,
                                                       std::ostream& out) {
  auto request = std::make_shared<GetUtilityDriveInfo>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto& partition : request->partitions) {
      out << partition.first << ": 0x" << std::hex << std::setfill('0')
          << std::setw(8) << partition.second << std::dec << std::endl;
    }
  }
  return HANDLED;
}

Command::Result CommandGo::operator()(XBOXInterface& interface,
                                      const ArgParser& args,
                                      std::ostream& out) {
  SendAndPrintMessage(interface, std::make_shared<Go>(), out);
  return HANDLED;
}

Command::Result CommandHalt::operator()(XBOXInterface& interface,
                                        const ArgParser& args,
                                        std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    SendAndPrintMessage(interface, std::make_shared<Halt>(), out);
  } else {
    SendAndPrintMessage(interface, std::make_shared<Halt>(thread_id), out);
  }

  return HANDLED;
}

Command::Result CommandIsBreak::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  int address;
  if (!args.Parse(0, address)) {
    out << "Missing required Address argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  auto request = std::make_shared<IsBreak>(address);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    switch (request->type) {
      case IsBreak::Type::NONE:
        out << "No breakpoint" << std::endl;
        break;

      case IsBreak::Type::WRITE:
        out << "Write" << std::endl;
        break;

      case IsBreak::Type::READ_OR_WRITE:
        out << "Read/Write" << std::endl;
        break;

      case IsBreak::Type::EXECUTE:
        out << "Execute" << std::endl;
        break;

      case IsBreak::Type::ADDRESS:
        out << "Previously set breakpoint" << std::endl;
        break;
    }
  }
  return HANDLED;
}

Command::Result CommandIsDebugger::operator()(XBOXInterface& interface,
                                              const ArgParser& args,
                                              std::ostream& out) {
  auto request = std::make_shared<IsDebugger>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << request->attached << std::endl;
  }
  return HANDLED;
}

Command::Result CommandIsStopped::operator()(XBOXInterface& interface,
                                             const ArgParser& args,
                                             std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    out << "Missing required thread_id argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  auto request = std::make_shared<IsStopped>(thread_id);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    if (!request->stopped) {
      out << "Not stopped." << std::endl;
    } else {
      out << *request->stop_reason << std::endl;
    }
  }

  return HANDLED;
}

Command::Result CommandListPerfCounters::operator()(XBOXInterface& interface,
                                                    const ArgParser& args,
                                                    std::ostream& out) {
  auto request = std::make_shared<PerformanceCounterList>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto& counter : request->counters) {
      out << std::left << std::setw(32) << counter.name << " 0x" << std::hex
          << counter.type << std::dec << std::endl;
    }
  }
  return HANDLED;
}

Command::Result CommandMagicBoot::operator()(XBOXInterface& interface,
                                             const ArgParser& args,
                                             std::ostream& out) {
  std::string path;
  if (!args.Parse(0, path)) {
    out << "Missing required path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  path = EnsureXFATStylePath(path);
  bool nodebug = args.ArgExists("nodebug");
  bool cold = args.ArgExists("cold");
  SendAndPrintMessage(interface,
                      std::make_shared<MagicBoot>(path, !nodebug, cold), out);
  return HANDLED;
}

Command::Result CommandMemoryMap::operator()(XBOXInterface& interface,
                                             const ArgParser& args,
                                             std::ostream& out) {
  auto request = std::make_shared<MemoryMapGlobal>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << std::setfill('0') << std::hex << std::setw(8)
        << "MmHighestPhysicalPage: 0x" << request->mm_highest_physical_page
        << " RetailPfnRegion: 0x" << request->retail_pfn_region
        << " SystemPteRange: 0x" << request->system_pte_range
        << " AvailablePages: " << std::dec << request->available_pages
        << " AllocatedPagesByUsage: " << request->allocated_pages_by_usage
        << " PfnDatabase: 0x" << std::hex << request->pfn_database
        << " AddressSpaceLock: " << std::dec << request->address_space_lock
        << " VadRoot: 0x" << std::hex << request->vad_root << " VadHint: 0x"
        << request->vad_hint << " VadFreeHint: 0x" << request->vad_free_hint
        << " MmNumberOfPhysicalPages: " << std::dec
        << request->mm_number_of_physical_pages
        << " MmAvailablePages: " << request->mm_available_pages << std::endl;
  }

  return HANDLED;
}

Command::Result CommandMakeDirectory::operator()(XBOXInterface& interface,
                                                 const ArgParser& args,
                                                 std::ostream& out) {
  std::string path;
  if (!args.Parse(0, path)) {
    out << "Missing required path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  path = EnsureXFATStylePath(path);
  SendAndPrintMessage(interface, std::make_shared<Mkdir>(path), out);
  return HANDLED;
}

Command::Result CommandModuleSections::operator()(XBOXInterface& interface,
                                                  const ArgParser& args,
                                                  std::ostream& out) {
  std::string name;
  if (!args.Parse(0, name)) {
    out << "Missing required name argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  auto request = std::make_shared<ModSections>(name);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto& m : request->sections) {
      out << m << std::endl;
    }
  }
  return HANDLED;
}

Command::Result CommandModuleLongName::operator()(XBOXInterface& interface,
                                                  const ArgParser& args,
                                                  std::ostream& out) {
  std::string name;
  if (!args.Parse(0, name)) {
    out << "Missing required name argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  auto request = std::make_shared<ModLongName>(name);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << request->path << std::endl;
  }
  return HANDLED;
}

Command::Result CommandModules::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  auto request = std::make_shared<Modules>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto& m : request->modules) {
      out << m << std::endl;
    }
  }
  return HANDLED;
}

Command::Result CommandNoStopOn::operator()(XBOXInterface& interface,
                                            const ArgParser& args,
                                            std::ostream& out) {
  uint32_t flags = 0;
  if (args.ArgExists("fce", "exception")) {
    flags |= NoStopOn::kFirstChanceException;
  }
  if (args.ArgExists("debugstr")) {
    flags |= NoStopOn::kDebugStr;
  }
  if (args.ArgExists("createthread")) {
    flags |= NoStopOn::kCreateThread;
  }
  if (args.ArgExists("stacktrace")) {
    flags |= NoStopOn::kStacktrace;
  }
  if (!flags) {
    flags = NoStopOn::kAll;
  }
  SendAndPrintMessage(interface, std::make_shared<NoStopOn>(flags), out);
  return HANDLED;
}

Command::Result CommandNotifyAt::operator()(XBOXInterface& base_interface,
                                            const ArgParser& args,
                                            std::ostream& out) {
  GET_DEBUGGERXBOXINTERFACE(base_interface, interface);
  uint32_t port;
  if (!args.Parse(0, port)) {
    out << "Missing required Port argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  if (port < 1024 || port > 65535) {
    out << "Invalid Port argument, must be between 1024 and 65535."
        << std::endl;
    return HANDLED;
  }

  IPAddress address(port);
  if (!interface.StartNotificationListener(address)) {
    out << "Failed to start notification listener on Port " << port
        << std::endl;
    return HANDLED;
  }

  bool drop_flag = args.ArgExists("drop");
  bool debug_flag = args.ArgExists("debug");
  SendAndPrintMessage(
      interface, std::make_shared<NotifyAt>(port, drop_flag, debug_flag), out);

  if (!drop_flag) {
    interface.AttachDebugNotificationHandler();
  } else {
    interface.DetachDebugNotificationHandler();
  }
  return HANDLED;
}

Command::Result CommandPutFile::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  std::string local_path;
  if (!args.Parse(0, local_path)) {
    out << "Missing required local_path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  std::string remote_path;
  if (!args.Parse(1, remote_path)) {
    out << "Missing required remote_path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  remote_path = EnsureXFATStylePath(remote_path);

  bool is_directory = std::filesystem::is_directory(local_path);
  if (!is_directory && !std::filesystem::is_regular_file(local_path)) {
    out << "Invalid local_path, must be a regular file or a directory."
        << std::endl;
    return HANDLED;
  }

  UploadFileOverwriteAction overwrite_action =
      args.ArgExists("allow_overwrite", "overwrite", "-f")
          ? UploadFileOverwriteAction::OVERWRITE
          : (is_directory ? UploadFileOverwriteAction::SKIP
                          : UploadFileOverwriteAction::ABORT);

  if (is_directory) {
    bool contents_only = args.ArgExists("--contents-only", "contents-only");
    bool flatten = args.ArgExists("--flatten", "flatten");
    UploadDirectory(interface, local_path, remote_path, overwrite_action,
                    contents_only, flatten, out);
  } else {
    UploadFile(interface, local_path, remote_path, overwrite_action, out);
  }

  return HANDLED;
}

Command::Result CommandQueryPerfCounters::operator()(XBOXInterface& interface,
                                                     const ArgParser& args,
                                                     std::ostream& out) {
  std::string name;
  if (!args.Parse(0, name)) {
    out << "Missing required name argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  std::shared_ptr<QueryPerformanceCounter> request;
  int type;
  if (args.Parse(1, type, interface.GetExpressionParser())) {
    request = std::make_shared<QueryPerformanceCounter>(name, type);
  } else {
    request = std::make_shared<QueryPerformanceCounter>(name);
  }

  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (const auto& map : request->parsed_maps) {
      out << map << std::endl;
    }
  }
  return HANDLED;
}

Command::Result CommandRename::operator()(XBOXInterface& interface,
                                          const ArgParser& args,
                                          std::ostream& out) {
  std::string path;
  std::string new_path;
  if (!args.Parse(0, path)) {
    out << "Missing required path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  if (!args.Parse(1, new_path)) {
    out << "Missing required new_path argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }
  path = EnsureXFATStylePath(path);
  new_path = EnsureXFATStylePath(new_path);

  SendAndPrintMessage(interface, std::make_shared<Rename>(path, new_path), out);
  return HANDLED;
}

Command::Result CommandReboot::operator()(XBOXInterface& interface,
                                          const ArgParser& args,
                                          std::ostream& out) {
  uint32_t flags = 0;
  if (args.ArgExists("wait")) {
    flags |= Reboot::kWait;
  }
  if (args.ArgExists("warm")) {
    flags |= Reboot::kWarm;
  }
  if (args.ArgExists("nodebug")) {
    flags |= Reboot::kNoDebug;
  }
  if (args.ArgExists("stop")) {
    flags |= Reboot::kStop;
  }
  SendAndPrintMessage(interface, std::make_shared<Reboot>(flags), out);
  return HANDLED;
}

Command::Result CommandResume::operator()(XBOXInterface& interface,
                                          const ArgParser& args,
                                          std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    out << "Missing required thread_id argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  SendAndPrintMessage(interface, std::make_shared<Resume>(thread_id), out);
  return HANDLED;
}

Command::Result CommandScreenshot::operator()(XBOXInterface& interface,
                                              const ArgParser& args,
                                              std::ostream& out) {
  auto request = std::make_shared<Screenshot>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
    return HANDLED;
  }

  std::string target_file = "Screenshot_";

  std::time_t result = std::time(nullptr);
  char buf[32] = {0};
  strftime(buf, 31, "%FT%T", std::localtime(&result));
  target_file += buf;

  uint32_t width = request->width;
  uint32_t height = request->height;
  uint32_t bpp = request->pitch / request->width;
  uint32_t format = request->format;

  auto& info = GetTextureFormatInfo(format);
  if (!info.IsValid()) {
    printf(
        "Unsupported screenshot format 0x%X - saving as .raw w:%d h:%d "
        "bytes_per_pixel:%d\n",
        format, width, height, bpp);
    SaveRawFile(target_file, width, height, bpp, format, request->data, out);
    return HANDLED;
  }

  SDL_Surface* surface =
      info.Convert(request->data, request->width, request->height);
  if (!surface) {
    out << "Conversion to PNG failed." << std::endl;
    return HANDLED;
  }

  target_file += ".png";
  if (IMG_SavePNG(surface, target_file.c_str())) {
    out << "Failed to save PNG file " << target_file << std::endl;
  }
  SDL_FreeSurface(surface);

  return HANDLED;
}

Command::Result CommandSetMem::operator()(XBOXInterface& interface,
                                          const ArgParser& args,
                                          std::ostream& out) {
  uint32_t address;
  auto result = args.Parse(0, address, interface.GetExpressionParser());
  if (!result) {
    if (result == ArgParser::ArgType::SYNTAX_ERROR) {
      out << "Syntax error " << result.message << std::endl;
    } else {
      out << "Missing required address argument." << std::endl;
    }
    PrintUsage();
    return HANDLED;
  }

  if (args.size() < 2) {
    out << "Missing required data string." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  std::string value;
  auto it = args.begin() + 1;
  for (; it != args.end(); ++it) {
    value += *it;
  }

  SendAndPrintMessage(interface, std::make_shared<SetMem>(address, value), out);
  return HANDLED;
}

Command::Result CommandStop::operator()(XBOXInterface& interface,
                                        const ArgParser& args,
                                        std::ostream& out) {
  SendAndPrintMessage(interface, std::make_shared<Stop>(), out);
  return HANDLED;
}

Command::Result CommandStopOn::operator()(XBOXInterface& interface,
                                          const ArgParser& args,
                                          std::ostream& out) {
  uint32_t flags = 0;
  if (args.ArgExists("fce", "exception")) {
    flags |= StopOn::kFirstChanceException;
  }
  if (args.ArgExists("debugstr")) {
    flags |= StopOn::kDebugStr;
  }
  if (args.ArgExists("createthread")) {
    flags |= StopOn::kCreateThread;
  }
  if (args.ArgExists("stacktrace")) {
    flags |= StopOn::kStacktrace;
  }
  if (!flags) {
    flags = StopOn::kAll;
  }
  SendAndPrintMessage(interface, std::make_shared<StopOn>(flags), out);
  return HANDLED;
}

Command::Result CommandSuspend::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    out << "Missing required thread_id argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  SendAndPrintMessage(interface, std::make_shared<Suspend>(thread_id), out);
  return HANDLED;
}

Command::Result CommandThreadInfo::operator()(XBOXInterface& interface,
                                              const ArgParser& args,
                                              std::ostream& out) {
  int thread_id;
  if (!args.Parse(0, thread_id)) {
    out << "Missing required thread_id argument." << std::endl;
    PrintUsage();
    return HANDLED;
  }

  auto request = std::make_shared<ThreadInfo>(thread_id);
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << "Suspend count: " << request->suspend_count << std::endl;
    out << "Priority: " << request->priority << std::endl;
    out << "Thread local storage addr: 0x" << std::hex << std::setw(8)
        << std::setfill('0') << request->tls_base << std::endl;
    out << "Start addr: 0x" << std::hex << std::setw(8) << std::setfill('0')
        << request->start << std::endl;
    out << "Base addr: 0x" << std::hex << std::setw(8) << std::setfill('0')
        << request->base << std::endl;
    out << "limit: " << request->limit << std::dec << std::endl;
  }
  return HANDLED;
}

Command::Result CommandThreads::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  auto request = std::make_shared<Threads>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto tid : request->threads) {
      out << tid << std::endl;
    }
  }
  return HANDLED;
}

Command::Result CommandWalkMem::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  auto request = std::make_shared<WalkMem>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    for (auto& region : request->regions) {
      out << "Base Address: 0x" << std::hex << std::setw(8) << std::setfill('0')
          << region.start << std::dec << " size: " << region.size
          << " protection: 0x" << std::hex << region.protect;
      for (auto& flag : region.flags) {
        out << " " << flag;
      }
      out << std::dec << std::endl;
    }
  }
  return HANDLED;
}

Command::Result CommandXBEInfo::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  std::string path;
  std::shared_ptr<XBEInfo> request;
  if (!args.Parse(0, path)) {
    request = std::make_shared<XBEInfo>();
  } else {
    path = EnsureXFATStylePath(path);
    bool on_disk_only = args.ArgExists("disk_only", "true");
    request = std::make_shared<XBEInfo>(path, on_disk_only);
  }

  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << "Name: " << request->name << " checksum " << std::hex
        << std::setfill('0') << std::setw(8) << request->checksum << std::dec
        << std::endl;
  }

  return HANDLED;
}

Command::Result CommandXTLInfo::operator()(XBOXInterface& interface,
                                           const ArgParser& args,
                                           std::ostream& out) {
  auto request = std::make_shared<XTLInfo>();
  interface.SendCommandSync(request);
  if (!request->IsOK()) {
    out << *request << std::endl;
  } else {
    out << "Last error: " << std::hex << std::setfill('0') << std::setw(8)
        << request->last_err << std::dec << std::endl;
  }
  return HANDLED;
}
