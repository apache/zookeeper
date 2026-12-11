#
# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.
#

FROM maven:3.10.2-eclipse-temurin-17-resolute

# The base image has an "ubuntu" user with UID 1000.
# Remove it, so that run.sh can add the local user with the same UID.
RUN userdel --remove ubuntu

RUN apt-get update
RUN apt-get install -y \
  g++ \
  make \
  cmake \
  autoconf \
  automake \
  pkg-config \
  libcppunit-dev \
  libtool \
  openssl \
  libssl-dev \
  libsasl2-modules-gssapi-mit \
  libsasl2-modules \
  libsasl2-dev \
  gnupg \
  subversion

