import type {SidebarsConfig} from '@docusaurus/plugin-content-docs';

const sidebars: SidebarsConfig = {
  docsSidebar: [
    {
      type: 'category',
      label: 'Introduction',
      collapsed: false,
      items: ['index', 'getting-started', 'dialect', 'quack'],
    },
    {
      type: 'category',
      label: 'SQL Server',
      collapsed: false,
      items: ['sql-server/linked-server', 'sql-server/recipes'],
    },
    {
      type: 'category',
      label: 'The TDS server',
      collapsed: false,
      items: ['serving', 'clients', 'security'],
    },
    {
      type: 'category',
      label: 'Reference',
      collapsed: false,
      items: ['reference/functions', 'reference/settings', 'reference/types', 'reference/conversions', 'reference/limitations'],
    },
    'embedding',
    'development',
  ],
};

export default sidebars;
