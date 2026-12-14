#!/usr/bin/env python
# ------------------------------------------------------------------------------
# Windscribe Build System
# Copyright (c) 2020-2026, Windscribe Limited. All rights reserved.
# ------------------------------------------------------------------------------
# purpose: to help with program arguments

import os

import base.utils as utl

ROOT_DIR = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


class ArgHelper:
    # general
    OPTION_HELP = "--help"
    OPTION_CLEAN_ONLY = "--clean-only"
    OPTION_DEBUG = "--debug"
    OPTION_DEV_MODE = "--dev-mode"
    # signing
    OPTION_NOTARIZE = "--notarize"
    # partial builds
    OPTION_BUILD_APP = "--build-app"
    OPTION_SIGN_APP = "--sign-app"
    OPTION_BUILD_INSTALLER = "--build-installer"
    OPTION_SIGN_INSTALLER = "--sign-installer"
    OPTION_BUILD_BOOTSTRAP = "--build-bootstrap"
    OPTION_SIGN_BOOTSTRAP = "--sign-bootstrap"
    OPTION_BUILD_TESTS = "--build-tests"
    OPTION_STATIC_ANALYSIS = "--static-analysis"
    OPTION_CLEAN = "--clean"
    # CI-specific options
    OPTION_CI_MODE = "--ci-mode"
    OPTION_BUILD_SYMBOLS = "--build-symbols"
    OPTION_UPDATE_TRANSLATIONS = "--update-translations"
    # linux packaging
    OPTION_BUILD_RPM = "--build-rpm"
    OPTION_BUILD_RPM_OPENSUSE = "--build-rpm-opensuse"
    OPTION_BUILD_DEB = "--build-deb"
    # integration selection
    OPTION_INTEGRATION = "--integration"
    # target architecture
    OPTION_TARGET_X86_64 = "--x86_64"  # this is the default
    OPTION_TARGET_ARM64 = "--arm64"

    options = list()
    options.append(("\nGeneral", ""))
    options.append((OPTION_HELP, "Prints this help menu"))
    options.append((OPTION_CLEAN_ONLY, "Cleans the temporary files created during building"))
    options.append((OPTION_DEBUG, "Build project as debug (note: uses x64-windows-static vcpkg triplet on Windows to produce release and debug deps)"))
    options.append((OPTION_DEV_MODE, "Developer build: disable signature verification and relax security checks. Never use for release builds."))
    options.append(("\nSigning", ""))
    options.append((OPTION_NOTARIZE, "Notarizes the app after building (Mac only, CI-only)"))
    options.append(("\nBuild specific components", ""))
    options.append((OPTION_BUILD_APP, "Build the app. On MacOS, also signs."))
    options.append((OPTION_SIGN_APP, "Sign the app (Windows). Sign Linux packages (.deb/.rpm) after build (Linux). Requires LINUX_SIGNING_GPG_KEY_ID, LINUX_UPDATE_MLDSA_KEY and LINUX_UPDATE_MLDSA_SIGNED_SUBKEY in env on Linux."))
    options.append((OPTION_BUILD_INSTALLER, "Build the installer. On MacOS, also signs."))
    options.append((OPTION_SIGN_INSTALLER, "Sign the installer (Windows only)"))
    options.append((OPTION_BUILD_BOOTSTRAP, "Build the bootstrap (Windows only)"))
    options.append((OPTION_SIGN_BOOTSTRAP, "Sign the bootstrap (Windows only)"))
    options.append((OPTION_BUILD_TESTS, "Build tests (only has an effect if --build-app is also used)"))
    options.append((OPTION_STATIC_ANALYSIS, "Run static analysis on the code"))
    options.append((OPTION_CLEAN, "Fully clean previous build files before building"))
    options.append(("\nCI-specific options", ""))
    options.append((OPTION_CI_MODE, "Used to indicate app is building on CI"))
    options.append((OPTION_BUILD_SYMBOLS, "Collect PDB symbol files (Windows only)"))
    options.append((OPTION_UPDATE_TRANSLATIONS, "Run lupdate to regenerate .ts translation files"))
    options.append(("\nLinux packaging", ""))
    options.append((OPTION_BUILD_RPM, "Build .rpm package for Red Hat and derivative distros"))
    options.append((OPTION_BUILD_RPM_OPENSUSE, "Build .rpm package for OpenSUSE and derivative distros"))
    options.append((OPTION_BUILD_DEB, "Build .deb package for Debian and derivative distros (default)"))
    options.append(("\nIntegration selection", ""))
    options.append(("--integration=<type>", "Integration to build (default: gui). Must match a file in cmake/integrations/"))
    options.append(("\nTarget Architecture", ""))
    options.append((OPTION_TARGET_X86_64, "Build for the Intel/AMD 64-bit x86 CPU architecture (default on x64 Windows) (Windows only)"))
    options.append((OPTION_TARGET_ARM64, "Cross-compile for ARM64 from x64 Windows. Not needed on ARM64 hardware, which builds natively by default."))

    def __init__(self, program_arg_list):
        self.args_only = program_arg_list[1:]

        # 4 main branches
        self.mode_clean_only = ArgHelper.OPTION_CLEAN_ONLY in program_arg_list
        self.mode_help = ArgHelper.OPTION_HELP in program_arg_list
        self.mode_debug = ArgHelper.OPTION_DEBUG in program_arg_list
        self.mode_dev = ArgHelper.OPTION_DEV_MODE in program_arg_list

        # building
        self.mode_clean = ArgHelper.OPTION_CLEAN in program_arg_list
        self.mode_build_app = ArgHelper.OPTION_BUILD_APP in program_arg_list
        self.mode_sign_app = ArgHelper.OPTION_SIGN_APP in program_arg_list
        self.mode_build_installer = ArgHelper.OPTION_BUILD_INSTALLER in program_arg_list
        self.mode_sign_installer = ArgHelper.OPTION_SIGN_INSTALLER in program_arg_list
        self.mode_build_bootstrap = ArgHelper.OPTION_BUILD_BOOTSTRAP in program_arg_list
        self.mode_sign_bootstrap = ArgHelper.OPTION_SIGN_BOOTSTRAP in program_arg_list
        self.mode_build_tests = ArgHelper.OPTION_BUILD_TESTS in program_arg_list
        self.mode_static_analysis = ArgHelper.OPTION_STATIC_ANALYSIS in program_arg_list

        # signing related
        self.mode_notarize = ArgHelper.OPTION_NOTARIZE in program_arg_list

        # CI related
        self.mode_ci = ArgHelper.OPTION_CI_MODE in program_arg_list
        self.mode_build_symbols = ArgHelper.OPTION_BUILD_SYMBOLS in program_arg_list
        self.mode_update_translations = ArgHelper.OPTION_UPDATE_TRANSLATIONS in program_arg_list

        # linux packaging
        no_packaging_selected = ArgHelper.OPTION_BUILD_RPM not in program_arg_list and \
            ArgHelper.OPTION_BUILD_RPM_OPENSUSE not in program_arg_list and \
            ArgHelper.OPTION_BUILD_DEB not in program_arg_list

        # BUILD_DEB defaults on when no other packaging type is asked for. Suppress
        # that default in sign-only mode (--sign-app with no --build-* flag) so the
        # standalone sign step doesn't try to also rebuild the .deb — it just signs
        # whatever's already in build-exe from a prior build invocation. This mirrors
        # the Windows split-step pattern.
        sign_only = self.mode_sign_app and not self.mode_build_app and not self.mode_build_installer
        self.mode_build_deb = (no_packaging_selected and not sign_only) or ArgHelper.OPTION_BUILD_DEB in program_arg_list
        self.mode_build_rpm = ArgHelper.OPTION_BUILD_RPM in program_arg_list
        self.mode_build_rpm_opensuse = ArgHelper.OPTION_BUILD_RPM_OPENSUSE in program_arg_list

        # integration type (--integration=gui|cli|...)
        self.integration_value = "gui"
        for arg in program_arg_list:
            if arg.startswith("--integration="):
                self.integration_value = arg.split("=", 1)[1]

        # target architecture. On Windows on Arm the host is the target unless --x86_64 is
        # requested. --arm64 is the cross-compile switch and only applies on x64 hardware.
        requested_x86_64 = ArgHelper.OPTION_TARGET_X86_64 in program_arg_list
        requested_arm64 = ArgHelper.OPTION_TARGET_ARM64 in program_arg_list
        self.host_is_arm64 = utl.IsWindowsArm64Host()
        if self.host_is_arm64 and not requested_x86_64:
            self.target_arm64 = True
            self.target_x86_64 = False
        else:
            self.target_arm64 = requested_arm64
            self.target_x86_64 = not requested_arm64

    def ci_mode(self):
        return self.mode_ci

    def dev_mode(self):
        return self.mode_dev

    def build_symbols(self):
        return self.mode_build_symbols

    def update_translations(self):
        return self.mode_update_translations or self.mode_ci

    def clean_only(self):
        return self.mode_clean_only

    def clean(self):
        return self.mode_clean

    def build_app(self):
        return self.mode_build_app

    def build_installer(self):
        return self.mode_build_installer

    def build_bootstrap(self):
        return self.mode_build_bootstrap

    def build_tests(self):
        return self.mode_build_tests

    def static_analysis(self):
        return self.mode_static_analysis

    def sign_app(self):
        return self.mode_sign_app

    def sign_installer(self):
        return self.mode_sign_installer

    def sign_bootstrap(self):
        return self.mode_sign_bootstrap

    def notarize(self):
        return self.mode_notarize

    def build_mode(self):
        return not self.mode_help and not self.mode_clean_only

    def help(self):
        return self.mode_help

    def build_rpm(self, distro):
        if (distro == "opensuse"):
            return self.mode_build_rpm_opensuse
        return self.mode_build_rpm

    def build_deb(self):
        return self.mode_build_deb

    def integration(self):
        return self.integration_value

    def build_debug(self):
        return self.mode_debug

    def target_x86_64_arch(self):
        return self.target_x86_64

    def target_arm64_arch(self):
        return self.target_arm64

    def native_arm64_host(self):
        return self.host_is_arm64 and self.target_arm64

    def invalid_mode(self):
        if self.mode_help:
            args = self.args_only[:]
            args.remove(ArgHelper.OPTION_HELP)
            if len(args) > 0:
                return "Cannot use help with any other argument"
        if self.mode_clean_only:
            args = self.args_only[:]
            if args.count(ArgHelper.OPTION_CLEAN_ONLY) > 0:
                args.remove(ArgHelper.OPTION_CLEAN_ONLY)
            if len(args) > 0:
                return "Cannot use clean-only with any other argument"
        integration_file = os.path.join(ROOT_DIR, "cmake", "integrations", self.integration_value + ".cmake")
        if not os.path.isfile(integration_file):
            return f"Integration not found: {integration_file}"
        return ""
