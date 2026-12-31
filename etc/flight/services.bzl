"""Flight YAML for driver services selected by the DaveOS build."""

load("@bazel_skylib//rules:write_file.bzl", "write_file")
load("//:daveos_config.bzl", "cfg")

# drvd notifies Flight once the driver serves its class. Wi-Fi loads its
# firmware over SDIO before reporting readiness.
def _driver(service_class, driver, timeout = 8):
    return """      - name: drvd_%s
        executable: /sbin/drvd
        options:
          args: ["%s", "/sbin/%s"]
          notify: true
          startup_timeout_secs: %d
        stdin: { where: CLOSE }
        stdout: { where: SYSLOG }
        stderr: { where: SYSLOG }""" % (driver, service_class, driver, timeout)

def _graph(name, out, subsystem, processes, deps):
    lines = ["subsystem:", "  - name: " + subsystem]
    if processes:
        lines += ["    static_process:"] + processes
    lines += [
        "    dep: " + json.encode(deps),
        "interface: [%s]" % subsystem,
        "autostart: [%s]" % subsystem,
        "",
    ]
    write_file(name = name, out = out, content = lines)

def driver_config(name, subsystem, service_class, driver):
    """Write a single-driver graph; keep the console independent of networking."""
    _graph(name, subsystem + ".yaml", subsystem, [_driver(service_class, driver)], ["syslogd", "getty"])

def net_services_config(name, out, nic_driver, nic_module_dep = None, wifi = False):
    """Always provide net_services, even if every network driver is built in."""
    processes = []
    deps = []
    if cfg("kernel_services") and cfg("svc_netnic"):
        processes.append(_driver("netnic", nic_driver))
    elif nic_module_dep:
        deps.append(nic_module_dep)
    if wifi and cfg("kernel_services") and cfg("kernel_wifi"):
        processes.append(_driver("netnic:1", "wifid", timeout = 30))
    if cfg("kernel_services") and cfg("svc_netd"):
        processes.append(_driver("net", "netd"))
    _graph(name, out, "net_services", processes, deps + ["syslogd"])
