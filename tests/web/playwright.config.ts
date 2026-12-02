import path from 'node:path'
import { defineConfig } from '@playwright/test'

const repoRoot = path.resolve(__dirname, '../..')
const baseURL = process.env.FSUSBLOG_E2E_ORIGIN || 'http://127.0.0.1:5080'

export default defineConfig({
  testDir: __dirname,
  testMatch: /.*\.spec\.ts$/,
  fullyParallel: true,
  forbidOnly: !!process.env.CI,
  retries: process.env.CI ? 1 : 0,
  workers: process.env.CI ? 2 : 4,
  timeout: 30_000,
  expect: {
    timeout: 10_000,
  },
  outputDir: path.join(repoRoot, 'build', 'playwright-results'),
  reporter: process.env.FSUSBLOG_WEB_JUNIT
    ? [
        ['list'],
        ['junit', { outputFile: process.env.FSUSBLOG_WEB_JUNIT }],
      ]
    : [['list']],
  use: {
    baseURL,
    trace: 'retain-on-failure',
  },
  projects: [
    {
      name: 'desktop-light',
      use: {
        browserName: 'chromium',
        viewport: { width: 1280, height: 800 },
        colorScheme: 'light',
      },
    },
    {
      name: 'desktop-dark',
      use: {
        browserName: 'chromium',
        viewport: { width: 1280, height: 800 },
        colorScheme: 'dark',
      },
    },
    {
      name: 'mobile-light',
      use: {
        browserName: 'chromium',
        viewport: { width: 390, height: 844 },
        colorScheme: 'light',
        isMobile: true,
        hasTouch: true,
      },
    },
    {
      name: 'mobile-dark',
      use: {
        browserName: 'chromium',
        viewport: { width: 390, height: 844 },
        colorScheme: 'dark',
        isMobile: true,
        hasTouch: true,
      },
    },
  ],
})
