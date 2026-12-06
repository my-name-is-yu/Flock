// Rules for the Web UI scripts. scripts/lint.py runs ESLint on changed lines only, so existing code
// meets these limits as it is rewritten. Model UI state as tagged unions ({ kind: 'a', ... } | { kind: 'b', ... })
// declared with JSDoc @typedef in // @ts-check files, and switch on kind with assertNever in the default case.
export default [
  {
    files: ['web/assets/**/*.js', 'web/assets/**/*.mjs'],
    ignores: ['web/assets/vendor/**'],
    languageOptions: { ecmaVersion: 'latest', sourceType: 'module' },
    linterOptions: { reportUnusedDisableDirectives: 'error' },
    rules: {
      complexity: ['error', 8],
      'max-depth': ['error', 3],
      'max-lines-per-function': ['error', { max: 50, skipBlankLines: true, skipComments: true }],
      'max-params': ['error', 3],
      'max-lines': ['error', { max: 300, skipBlankLines: true, skipComments: true }],
      'max-nested-callbacks': ['error', 3],
      'no-else-return': ['error', { allowElseIf: false }],
      'no-lonely-if': 'error',
      'no-nested-ternary': 'error',
      'no-unneeded-ternary': 'error',
      eqeqeq: 'error',
      'no-implicit-coercion': 'error',
      'no-param-reassign': 'error',
      'prefer-const': 'error',
      'no-var': 'error',
      'no-unused-vars': 'error',
      'no-useless-return': 'error',
      'consistent-return': 'error',
      'default-case-last': 'error',
      'no-fallthrough': 'error',
      'no-empty': 'error',
    },
  },
];
