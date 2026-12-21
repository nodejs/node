{
  'variables': {
    'perfetto_sdk_sources': [
      'include/perfetto.h',
      'sdk/perfetto.cc',
      'sdk/perfetto.h',
    ]
  },
  'targets': [
    {
      'target_name': 'perfetto_sdk',
      'type': 'static_library',
      'toolsets': ['host', 'target'],
      'include_dirs': [ 'sdk' ],
      'direct_dependent_settings': {
        # Use like `#include "perfetto.h"`
        'include_dirs': [ 'include' ],
      },
      'sources': [
        '<@(perfetto_sdk_sources)',
      ],
      'conditions': [
        ['OS=="win"', {
          'defines': [
            'WIN32_LEAN_AND_MEAN',
            'NOMINMAX',
          ],
        }],
      ],
    },
  ]
}
