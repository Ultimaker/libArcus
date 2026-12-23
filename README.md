# Arcus

<p align="center">
    <a href="https://github.com/Ultimaker/libArcus/actions/workflows/conan-package.yml" alt="Conan Package">
        <img src="https://github.com/Ultimaker/libarcus/actions/workflows/conan-package.yml/badge.svg" /></a>
    <a href="https://github.com/Ultimaker/libArcus/issues" alt="Open Issues">
        <img src="https://img.shields.io/github/issues/ultimaker/libarcus" /></a>
    <a href="https://github.com/Ultimaker/libArcus/issues?q=is%3Aissue+is%3Aclosed" alt="Closed Issues">
        <img src="https://img.shields.io/github/issues-closed/ultimaker/libarcus?color=g" /></a>
    <a href="https://github.com/Ultimaker/libArcus/pulls" alt="Pull Requests">
        <img src="https://img.shields.io/github/issues-pr/ultimaker/libarcus" /></a>
    <a href="https://github.com/Ultimaker/libArcus/graphs/contributors" alt="Contributors">
        <img src="https://img.shields.io/github/contributors/ultimaker/libarcus" /></a>
    <a href="https://github.com/Ultimaker/libArcus" alt="Repo Size">
        <img src="https://img.shields.io/github/repo-size/ultimaker/libarcus?style=flat" /></a>
    <a href="https://github.com/Ultimaker/libArcus/blob/master/LICENSE" alt="License">
        <img src="https://img.shields.io/github/license/ultimaker/libarcus?style=flat" /></a>
</p>

This library contains C++ code for creating a socket in a thread and using this socket to send and receive messages
based on the Protocol Buffers library. It is designed to facilitate the communication between Cura and its backend and similar code.

<br>

[![OpenSSF Scorecard](https://api.securityscorecards.dev/projects/github.com/Ultimaker/libArcus/badge)](https://api.securityscorecards.dev/projects/github.com/Ultimaker/libArcus)

<br>

## License

![License](https://img.shields.io/github/license/ultimaker/libarcus?style=flat)  
Arcus is released under terms of the AGPLv3 License. Terms of the license can be found in the LICENSE file. Or at
http://www.gnu.org/licenses/agpl.html

> But in general it boils down to:  
> **You need to share the source of any Arcus modifications if you make an application with Arcus.**

## System Requirements

### Windows
- Python 3.8 or higher
- Ninja 1.10 or higher
- VS2022 or higher
- CMake 3.23 or higher
- nmake
- protobuf
- zlib
- Conan 2.7.0 or higher

### MacOs
- Python 3.8 or higher
- Ninja 1.10 or higher
- apply clang 11 or higher
- CMake 3.23 or higher
- make
- protobuf
- zlib
- Conan 2.7.0 or higher

### Linux
- Python 3.8 or higher
- Ninja 1.10 or higher
- gcc 12 or higher
- CMake 3.23 or higher
- make
- protobuf
- zlib
- Conan 2.7.0 or higher


## How To Build

If you want to develop Cura with libArcus see the Cura Wiki: [Running Cura from source](https://github.com/Ultimaker/Cura/wiki/Running-Cura-from-Source)

### 1. Configure Conan

Install [Conan 2](https://docs.conan.io/2/installation.html) in a Python virtual environment and
use [UltiMaker's Conan configuration](https://github.com/Ultimaker/conan-config).
Conan 2 stores profiles separately from Conan 1. Skip `conan profile detect` only if you
already have a working Conan 2 `default` profile for your compiler. If you copied a Conan 1
profile into Conan 2 as `default`, back it up and use `conan profile detect --force` to replace it.

```bash
python -m pip install "conan>=2.7.0,<3"
conan config install https://github.com/Ultimaker/conan-config.git
conan profile detect
```

Keep the public `cura` remote enabled. Conan downloads `standardprojectsettings` and
`sentrylibrary` from this remote without a login. If you previously removed `cura`,
rerun the `conan config install` command above to restore it.

### 2. Clone libArcus
```bash
git clone https://github.com/Ultimaker/libArcus.git
cd libArcus
```

### 3. Install & Build libArcus (Release OR Debug)

#### Release
```bash
conan install . -s build_type=Release --build=missing
cmake --preset conan-release
cmake --build --preset conan-release
```

#### Debug

```bash
conan install . -s build_type=Debug --build=missing
cmake --preset conan-debug
cmake --build --preset conan-debug
```

## Creating a new Arcus Conan package

Use the same profile and build type for libArcus and the consuming project. The examples below
use Release. For Debug, use `-s build_type=Debug` with both `conan create` and `conan install`.

In the consuming project's Conan recipe, require `arcus/<version>` using the version from
[conandata.yml](conandata.yml). If the requirement includes a user and channel, match them
when creating the package or registering an editable checkout. For example,
`arcus/<version>@ultimaker/stable` is a separate reference and needs
`--user=ultimaker --channel=stable` on both `conan create` and `conan editable add`.

From the libArcus root, build and test the package in the local Conan cache. If you have a
different system `protoc`, put the one from the Protobuf package specified in
[conanfile.py](conanfile.py) first on your `PATH` before running the package test.

```shell
conan create . -s build_type=Release --build=missing
```

From the consuming project's root, install its dependencies.

```shell
conan install . -s build_type=Release --build=missing
```

## Developing libArcus In Editable Mode

To use your checkout without creating a package after each change, build libArcus as in step 3
for the consuming project's build type. From the libArcus root, register the checkout under
the same package reference the project requires.

```bash
conan editable add .
```

To switch back to the cached package, run `conan editable remove .` from the libArcus root.
After either change, rerun the consuming project's `conan install` command above with the
same build type, then reconfigure and rebuild the project.

## Using the Socket


The socket assumes a very simple and strict wire protocol: one 32-bit integer with
a header, one 32-bit integer with the message size, one 32-bit integer with a type id
then a byte array containing the message as serialized by Protobuf. The receiving side
checks for these fields and will deserialize the message, after which it can be processed 
by the application.

To send or receive messages, the message first needs to be registered on both sides with 
a call to `registerMessageType()`. You can also register all messages from a Protobuf 
 .proto file with a call to `registerAllMessageTypes()`. For the Python bindings, this 
is the only supported way of registering since there are no Python classses for 
individual message types.

The Python bindings expose the same API as the Public C++ API, except for the missing
`registerMessageType()` and the individual messages. The Python bindings wrap the
messages in a class that exposes the message's properties as Python properties, and
can thus be set the same way you would set any other Python property. 

The exception is repeated fields. Currently, only repeated messages are supported, which
can be created through the `addRepeatedMessage()` method. `repeatedMessageCount()` will
return the number of repeated messages on an object and `getRepeatedMessage()` will get
a certain instance of a repeated message. See python/PythonMessage.h for more details.

Origin of the Name
==================

The name Arcus is from the Roman god Arcus. This god is the roman equivalent of
the goddess Iris, who is the personification of the rainbow and the messenger
of the gods.

Java
====
There is a Java port of libArcus, which can be found [here](https://github.com/Ocarthon/libArcus-Java).
