// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

['US/Pacific-New', 'SystemV/EST5EDT', 'Canada/East-Saskatchewan', 'Factory',
 'PST', 'pst']
    .forEach((timeZone) => {
      assertThrows(
          () => new Intl.DateTimeFormat(undefined, {timeZone}), RangeError);
    });
