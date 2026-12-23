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
Skip `conan profile detect` if you already have a `default` profile for your compiler.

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

From the libArcus root, build and test the package in the local Conan cache.
The recipe reads the version from [conandata.yml](conandata.yml).

```shell
conan create . --build=missing
```

In the consuming project, require the matching `arcus/<version>` in its Conan recipe and run
the following command from that project's root.

```shell
conan install . --build=missing
```

## Developing libArcus In Editable Mode

To use your local build without creating a package after each change, build libArcus for the
same configuration as the consuming project, then run this from the libArcus root.

```bash
conan editable add .
```

Conan now uses the local checkout for the matching `arcus/<version>` requirement.
If the requirement includes a user and channel, pass `--user=<username> --channel=<channel>`
to `conan create` or `conan editable add`.

To switch back to the cached package, run `conan editable remove .` from the libArcus root.
After either change, run `conan install . --build=missing` in the consuming project, then
reconfigure and rebuild it.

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
